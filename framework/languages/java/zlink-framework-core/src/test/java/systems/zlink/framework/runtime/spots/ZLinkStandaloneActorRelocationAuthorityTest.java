package systems.zlink.framework.runtime.spots;

import static org.junit.jupiter.api.Assertions.*;

import static systems.zlink.framework.runtime.spots.ZLinkSealedActorInventoryFixture.INVENTORY_PREFIX;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.OPEN;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.STAGE_DEADLINE;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.descriptor;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.targetAttempt;
import static systems.zlink.framework.runtime.spots.ZLinkStandaloneActorRelocationFixture.standaloneFixture;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.params.ParameterizedTest;
import org.junit.jupiter.params.provider.EnumSource;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.errors.ZLinkFrameworkException;
import systems.zlink.framework.locationprovider.ZLinkStoreScanPageResult;
import systems.zlink.framework.locationprovider.ZLinkStoreScanRequest;
import systems.zlink.framework.locations.*;
import systems.zlink.framework.runtime.internal.locations.*;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator.AuthorityConflictException;
import systems.zlink.framework.runtime.internal.locations.ZLinkOwnerLeaseReleaseResult;
import systems.zlink.framework.runtime.internal.locations.ZLinkStandaloneActorInventoryTestAccess;
import systems.zlink.framework.runtime.locations.ZLinkActorAuthorityPayloadCodec;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;
import systems.zlink.framework.runtime.protocol.ServiceWireConstants;
import systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.StoreKind;

import java.time.Duration;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.CompletionException;

final class ZLinkStandaloneActorRelocationAuthorityTest {
    private static final Duration TIMEOUT = Duration.ofSeconds(2);
    private static final byte[] APPLICATION_STATE = {1};

    @Test
    void targetCannotReadSourceBeforeCapture() {
        var fixture = standaloneFixture(RoutingId.from("uncaptured-target"), "uncaptured-owner");
        var source = snapshot(fixture);
        var rejected =
                assertThrows(
                        CompletionException.class,
                        () ->
                                fixture.coordinator
                                        .readStandaloneSource(
                                                source.relocation().relocationId(),
                                                fixture.authorityKey,
                                                OPEN)
                                        .toCompletableFuture()
                                        .join());
        assertInstanceOf(
                systems.zlink.framework.runtime.internal.locations
                        .ZLinkAggregateRelocationCoordinator.RelocationDataLostException.class,
                rejected.getCause());
    }

    @ParameterizedTest
    @EnumSource(StoreKind.class)
    void preparedStoreCasRejectsExpiredTargetLease(StoreKind storeKind) {
        var fixture = standaloneFixture(RoutingId.from("lease-target"), "lease-owner", storeKind);
        var request = fixture.request(APPLICATION_STATE);
        stage(fixture, request);
        var prepared = targetAttempt(fixture.target, request.fence()).prepared().join();
        var before = snapshot(fixture);
        assertEquals(
                ZLinkOwnerLeaseReleaseResult.RELEASED,
                fixture.locations
                        .releaseOwnerLease(fixture.targetOwner)
                        .toCompletableFuture()
                        .join());
        var failure =
                assertThrows(
                        CompletionException.class,
                        () ->
                                fixture.coordinator
                                        .commit(prepared, OPEN)
                                        .toCompletableFuture()
                                        .join());
        assertInstanceOf(AuthorityConflictException.class, failure.getCause());
        var after = snapshot(fixture);
        assertEquals(before.storeVersion(), after.storeVersion());
        assertEquals(before.ownerId(), after.ownerId());
        assertEquals(before.allocation(), after.allocation());
        assertEquals(before.authorityOwnerGeneration(), after.authorityOwnerGeneration());
        assertEquals(before.relocation(), after.relocation());
    }

    @ParameterizedTest
    @EnumSource(StoreKind.class)
    void preparedStoreCasPublishesAfterTargetDescriptorLifecycleChanges(StoreKind storeKind) {
        var fixture =
                standaloneFixture(
                        RoutingId.from("descriptor-target"), "descriptor-owner", storeKind);
        var request = fixture.request(APPLICATION_STATE);
        stage(fixture, request);
        var prepared = targetAttempt(fixture.target, request.fence()).prepared().join();
        replaceTargetDescriptor(fixture, request.targetNodeGeneration() + 1);

        var published = fixture.coordinator.commit(prepared, OPEN).toCompletableFuture().join();
        var committed = snapshot(fixture);
        assertEquals(fixture.targetOwner.ownerId(), committed.ownerId());
        assertEquals(fixture.targetRid, committed.allocation().descriptor().rid());
        assertEquals(
                published.targetOwnerGeneration(fixture.authorityKey),
                committed.authorityOwnerGeneration());
        assertTrue(
                committed.authorityOwnerGeneration()
                        > fixture.sourceSnapshot.authorityOwnerGeneration());
        assertEquals("committed", committed.relocation().phase());
    }

    @ParameterizedTest
    @EnumSource(StoreKind.class)
    void standaloneCommitAndAggregatePrepareCountActorSlotsAcrossTargetLifecycles(
            StoreKind storeKind) {
        var fixture = standaloneFixture(RoutingId.from("full-target"), "full-owner", storeKind);
        var request = fixture.request(APPLICATION_STATE);
        stage(fixture, request);
        var prepared = targetAttempt(fixture.target, request.fence()).prepared().join();
        var before = snapshot(fixture);
        var descriptor = new ZLinkMeshNodeDescriptorKey("mesh", fixture.targetRid);
        var locations = fixture.locations;
        var target =
                descriptor(
                        fixture.targetRid,
                        request.targetNodeGeneration(),
                        fixture.targetOwner,
                        fixture.targetEntry);
        var pending =
                assertInstanceOf(
                        ZLinkObjectReserved.class,
                        locations
                                .reserve(
                                        new ZLinkObjectReservationRequest(
                                                ZLinkPlacementObjectKind.ACTOR,
                                                ZLinkAuthorityKeyCodec.actor(
                                                        "pending-target-actor"),
                                                before.allocation().stableType(),
                                                "creation-root",
                                                new byte[32],
                                                32,
                                                descriptor,
                                                request.targetNodeGeneration(),
                                                fixture.targetOwner,
                                                before.payload(),
                                                ZLinkPlacementCapacityBundle.actor(
                                                        target.capacity().actors().limit())),
                                        OPEN)
                                .toCompletableFuture()
                                .join());
        long newGeneration = request.targetNodeGeneration() + 1;
        replaceTargetDescriptor(fixture, newGeneration);

        var rejected =
                assertThrows(
                        CompletionException.class,
                        () ->
                                fixture.coordinator
                                        .commit(prepared, OPEN)
                                        .toCompletableFuture()
                                        .join());
        assertInstanceOf(AuthorityConflictException.class, rejected.getCause());
        var aggregate =
                new ZLinkAggregatePrepareRequest(
                        UUID.randomUUID(),
                        1,
                        List.of(
                                new ZLinkAggregateParticipant(
                                        fixture.authorityKey,
                                        before.objectGeneration(),
                                        before.authorityOwnerGeneration(),
                                        before.storeVersion(),
                                        ZLinkAuthorityGenerationTransition.NEW_OWNER,
                                        before.payload(),
                                        new byte[] {1})),
                        descriptor,
                        newGeneration,
                        ZLinkPlacementCapacityBundle.actor(1),
                        fixture.targetOwner);
        assertInstanceOf(
                ZLinkAggregateConflict.class,
                locations.prepareAggregate(aggregate, OPEN).toCompletableFuture().join());
        assertEquals(before.storeVersion(), snapshot(fixture).storeVersion());
        assertTrue(
                locations
                        .releaseEndedReservation(
                                pending.reservation().authorityKey(),
                                pending.reservation().storeVersion(),
                                OPEN)
                        .toCompletableFuture()
                        .join());
        assertInstanceOf(
                ZLinkAggregatePrepared.class,
                locations.prepareAggregate(aggregate, OPEN).toCompletableFuture().join());
    }

    private static void replaceTargetDescriptor(
            ZLinkStandaloneActorRelocationFixture fixture, long generation) {
        var locations = fixture.locations;
        assertEquals(
                ZLinkLocationWriteStatus.STORED,
                locations
                        .removeMeshNode(
                                new ZLinkMeshNodeDescriptorKey("mesh", fixture.targetRid),
                                fixture.targetOwner)
                        .toCompletableFuture()
                        .join());
        assertEquals(
                ZLinkLocationWriteStatus.STORED,
                locations
                        .updateMeshNode(
                                descriptor(
                                        fixture.targetRid,
                                        generation,
                                        fixture.targetOwner,
                                        fixture.targetEntry),
                                ZLinkLocationWriteIntent.NEW_CLAIM)
                        .toCompletableFuture()
                        .join()
                        .status());
    }

    @Test
    void skippedFirstAttemptReportsAStaleLocationConflict() {
        var fixture =
                standaloneFixture(
                        RoutingId.from("skipped-attempt-target"), "skipped-attempt-owner");
        var request = fixture.request(APPLICATION_STATE, 2);
        var failure = assertThrows(CompletionException.class, () -> stage(fixture, request));
        var conflict = assertInstanceOf(ZLinkFrameworkException.class, failure.getCause());
        assertEquals(ZLinkFrameworkErrorKind.UNAVAILABLE, conflict.kind());
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_ACTOR_LOCATION_STALE,
                ZLinkCanonicalRelocationStateMachine.wireFailureCode(conflict));
        assertEquals(fixture.sourceSnapshot.ownerId(), snapshot(fixture).ownerId());
    }

    @Test
    void sameTargetNextAttemptPreservesDigestAndFencesOldPublication() {
        var fixture = standaloneFixture(RoutingId.from("same-target"), "same-owner");
        var first = fixture.request(APPLICATION_STATE);
        var next = fixture.request(APPLICATION_STATE, 2);
        stage(fixture, first);
        var old = targetAttempt(fixture.target, first.fence()).prepared().join();
        var oldAuthority = snapshot(fixture);
        stage(fixture, next);
        var nextAuthority = snapshot(fixture);
        assertEquals(
                "2", nextAuthority.relocation().target().required("attemptGeneration").asText());
        assertEquals(digest(oldAuthority), digest(nextAuthority));
        assertNotEquals(oldAuthority.storeVersion(), nextAuthority.storeVersion());
        assertArrayEquals(oldAuthority.payload(), nextAuthority.payload());
        var rejected =
                assertThrows(
                        CompletionException.class,
                        () -> fixture.coordinator.commit(old, OPEN).toCompletableFuture().join());
        assertInstanceOf(AuthorityConflictException.class, rejected.getCause());
        assertEquals(nextAuthority.storeVersion(), snapshot(fixture).storeVersion());
        fixture.source
                .publish(fixture.targetRid, next.fence(), TIMEOUT)
                .toCompletableFuture()
                .join();
        assertEquals(fixture.targetOwner.ownerId(), snapshot(fixture).ownerId());
        assertTrue(fixture.inventoryOperations.isEmpty(), fixture.inventoryOperations::toString);
    }

    @Test
    void standaloneActorSealsSourcePayloadAndPublishesPreparedTargetWithoutStoreInventory() {
        var first = standaloneFixture(RoutingId.from("target-one"), "owner-one");
        var second = standaloneFixture(RoutingId.from("target-two"), "owner-two");
        assertEquals(first.authorityKey, second.authorityKey);
        assertEquals(first.sourceSnapshot.storeVersion(), second.sourceSnapshot.storeVersion());
        assertArrayEquals(first.sourceSnapshot.payload(), second.sourceSnapshot.payload());
        String expected =
                ZLinkStandaloneActorInventoryTestAccess.digest(
                        first.authorityKey, first.sourceSnapshot);
        assertAll(() -> verifyMove(first, expected), () -> verifyMove(second, expected));
    }

    private static void verifyMove(ZLinkStandaloneActorRelocationFixture fixture, String expected) {
        var preparing = snapshot(fixture);
        var root = fixture.request(APPLICATION_STATE);
        stage(fixture, root);
        var captured = fixture.captured.get();
        var prepared = snapshot(fixture);
        var inventory =
                assertInstanceOf(
                        ZLinkStoreScanPageResult.class,
                        fixture.store
                                .scan(
                                        new ZLinkStoreScanRequest(INVENTORY_PREFIX, null, 16),
                                        OPEN::isCancellationRequested)
                                .toCompletableFuture()
                                .join());

        fixture.source
                .publish(fixture.targetRid, root.fence(), TIMEOUT)
                .toCompletableFuture()
                .join();
        var committed = snapshot(fixture);
        var payload =
                new ZLinkActorAuthorityPayloadCodec().decode(committed.payload()).orElseThrow();
        assertAll(
                () -> assertEquals(expected, digest(preparing), "Preparing must hash source bytes"),
                () -> assertEquals("captured", captured.relocation().phase()),
                () -> assertEquals(expected, digest(captured), "Capture must retain source digest"),
                () -> assertEquals(expected, digest(prepared), "Prepare must retain source digest"),
                () ->
                        assertEquals(
                                fixture.sourceSnapshot.storeVersion(),
                                captured.relocation().coordinatorExpectedStoreVersion()),
                () ->
                        assertTrue(
                                inventory.value().items().isEmpty(),
                                "Restore must have no Store inventory"),
                () ->
                        assertTrue(
                                fixture.inventoryOperations.isEmpty(),
                                fixture.inventoryOperations::toString),
                () -> assertEquals(fixture.targetOwner.ownerId(), payload.ownerId()),
                () -> assertEquals(fixture.targetRid, payload.nodeRid()),
                () -> assertEquals(fixture.targetEntry, payload.currentSpotId()),
                () -> assertEquals(root.targetNodeGeneration(), payload.nodeGeneration()),
                () -> assertEquals(root.targetNodeGeneration(), payload.currentSpotGeneration()));
    }

    private static void stage(
            ZLinkStandaloneActorRelocationFixture fixture,
            ZLinkSpotRetireControl.StageRequest request) {
        fixture.source
                .stage(fixture.targetRid, request, TIMEOUT, STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
    }

    private static ZLinkAuthoritySnapshot snapshot(ZLinkStandaloneActorRelocationFixture fixture) {
        return assertInstanceOf(
                ZLinkAuthoritySnapshot.class,
                fixture.locations.read(fixture.authorityKey, OPEN).toCompletableFuture().join());
    }

    private static String digest(ZLinkAuthoritySnapshot authority) {
        return authority.relocation().json().required("sourceInventorySha256").asText();
    }
}
