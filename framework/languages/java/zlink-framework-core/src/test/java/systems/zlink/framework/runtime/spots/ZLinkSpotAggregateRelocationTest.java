package systems.zlink.framework.runtime.spots;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertThrows;

import static systems.zlink.framework.runtime.spots.ZLinkSealedActorInventoryFixture.INVENTORY_PREFIX;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.*;

import org.junit.jupiter.api.Test;

import systems.zlink.framework.locationprovider.ZLinkStoreDelete;
import systems.zlink.framework.locationprovider.ZLinkStoreKey;
import systems.zlink.framework.locationprovider.ZLinkStoreWriteRequest;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;

import java.time.Duration;
import java.util.List;

final class ZLinkSpotAggregateRelocationTest {
    @Test
    void missingSealedInventoryFailsBeforeRestore() {
        var fixture = new ZLinkSpotAggregateRelocationFixture();
        var root = new ZLinkStoreKey(INVENTORY_PREFIX + fixture.relocationId + ":1:root");
        fixture.store
                .write(
                        new ZLinkStoreWriteRequest(List.of(), List.of(new ZLinkStoreDelete(root))),
                        () -> false)
                .toCompletableFuture()
                .join();
        var failure =
                assertThrows(
                        java.util.concurrent.CompletionException.class,
                        () ->
                                fixture.source
                                        .stage(
                                                fixture.targetRid,
                                                fixture.request(new byte[] {1}),
                                                Duration.ofSeconds(2),
                                                STAGE_DEADLINE)
                                        .toCompletableFuture()
                                        .join());
        var result =
                assertInstanceOf(
                        systems.zlink.framework.errors.ZLinkFrameworkException.class,
                        failure.getCause());
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.DATA_LOST, result.kind());
        assertEquals(0, fixture.endpoint.staged.get());
        assertEquals(0, fixture.prepareInvocations.get());
    }

    @Test
    void aggregateRetryAttemptTwoReadsGenerationOneInventory() {
        var fixture = new ZLinkSpotAggregateRelocationFixture();
        var request = fixture.request(new byte[] {1}, 2);

        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();

        assertEquals(2, fixture.sentPrepare.get().targetAttemptGeneration());
        var attempt =
                targetAttempt(
                        fixture.target, new ZLinkSpotRetireControl.Fence(fixture.relocationId, 2));
        assertNotNull(attempt);
        var prepared = attempt.prepared().join();
        assertEquals(fixture.relocationId, prepared.fence().aggregateId());
        assertEquals(1, prepared.fence().aggregateGeneration());
        assertEquals(
                2,
                assertInstanceOf(
                                ZLinkAggregateRelocationCoordinator.AggregatePrepared.class,
                                prepared)
                        .request()
                        .targetAttemptGeneration());
        assertEquals(1, fixture.endpoint.staged.get());

        fixture.source
                .publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();

        assertEquals(1, fixture.endpoint.published.get());
    }

    @Test
    void aggregateRetryAttemptTwoAbortsGenerationOnePreparedFence() {
        var fixture = new ZLinkSpotAggregateRelocationFixture();
        var request = fixture.request(new byte[] {1}, 2);

        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();

        fixture.source
                .abort(fixture.targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();
    }
}
