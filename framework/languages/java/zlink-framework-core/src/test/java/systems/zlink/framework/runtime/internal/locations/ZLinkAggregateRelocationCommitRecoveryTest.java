package systems.zlink.framework.runtime.internal.locations;

import static org.junit.jupiter.api.Assertions.assertAll;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import static systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationAttemptTest.FENCE;
import static systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationAttemptTest.MEMBER;
import static systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationAttemptTest.OPEN;
import static systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationAttemptTest.PRIMARY;

import org.junit.jupiter.api.Test;

import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationAttemptTest.Fixture;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryLocationStore;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryProviderLocationStore;

import java.util.List;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.CompletionStage;

final class ZLinkAggregateRelocationCommitRecoveryTest {
    @Test
    void providerCommitAfterRepresentativeCleanup() {
        commitAfterRepresentativeCleanup(provider());
    }

    @Test
    void inMemoryCommitAfterRepresentativeCleanup() {
        commitAfterRepresentativeCleanup(new ZLinkInMemoryLocationStore());
    }

    @Test
    void providerLostCommitReplyAfterCleanup() {
        lostCommitReplyAfterCleanup(provider());
    }

    @Test
    void inMemoryLostCommitReplyAfterCleanup() {
        lostCommitReplyAfterCleanup(new ZLinkInMemoryLocationStore());
    }

    @Test
    void providerCommitRequiresTheRepresentativeFence() {
        requiresTheRepresentativeFence(provider());
    }

    @Test
    void inMemoryCommitRequiresTheRepresentativeFence() {
        requiresTheRepresentativeFence(new ZLinkInMemoryLocationStore());
    }

    @Test
    void providerLostReplyConfirmsTheRecordedAttempt() {
        confirmsTheRecordedAttempt(provider());
    }

    @Test
    void inMemoryLostReplyConfirmsTheRecordedAttempt() {
        confirmsTheRecordedAttempt(new ZLinkInMemoryLocationStore());
    }

    private static void confirmsTheRecordedAttempt(ZLinkLocationRepository store) {
        var intercepted = ZLinkAggregateRelocationCoordinatorTestAccess.interceptingStore(store);
        var fixture = new Fixture(intercepted);
        var first = fixture.prepare(1, fixture.captured, fixture.target).join();
        var second = fixture.prepare(2, fixture.read(PRIMARY), fixture.target).join();
        var lost = new IllegalStateException("commit reply lost");
        ZLinkAggregateRelocationCoordinatorTestAccess.interceptCommit(
                fixture.coordinator,
                submit ->
                        submit.get().thenCompose(ignored -> CompletableFuture.failedFuture(lost)));
        assertEquals(
                FENCE,
                fixture.coordinator
                        .commit(second, List.of(), OPEN)
                        .toCompletableFuture()
                        .join()
                        .fence());
        var rejected = fixture.coordinator.commit(first, List.of(), OPEN).toCompletableFuture();
        assertSame(lost, assertThrows(CompletionException.class, rejected::join).getCause());
    }

    private static ZLinkLocationRepository provider() {
        return new ZLinkProviderLocationRepository(new ZLinkInMemoryProviderLocationStore());
    }

    private static void requiresTheRepresentativeFence(ZLinkLocationRepository store) {
        var fixture = new Fixture(store);
        var first = fixture.prepare(1, fixture.captured, fixture.target).join();
        var second = fixture.prepare(2, fixture.read(PRIMARY), fixture.target).join();
        var current = fixture.read(PRIMARY);
        var member = fixture.read(MEMBER);
        assertAll(
                () -> assertEquals(ZLinkAggregateCommitResult.STALE, commit(store, first)),
                () ->
                        assertEquals(
                                ZLinkAggregateCommitResult.STALE,
                                store.commitAggregate(
                                                FENCE,
                                                List.of(),
                                                OPEN,
                                                MEMBER,
                                                1,
                                                member.storeVersion())
                                        .toCompletableFuture()
                                        .join()),
                () ->
                        assertEquals(
                                ZLinkAggregateCommitResult.STALE,
                                store.commitAggregate(
                                                FENCE,
                                                List.of(),
                                                OPEN,
                                                PRIMARY,
                                                0,
                                                current.storeVersion())
                                        .toCompletableFuture()
                                        .join()),
                () -> assertEquals(current.storeVersion(), fixture.read(PRIMARY).storeVersion()));
        assertEquals(ZLinkAggregateCommitResult.COMMITTED, commit(store, second));
        assertEquals(ZLinkAggregateCommitResult.STALE, commit(store, first));
        assertEquals(ZLinkAggregateCommitResult.ALREADY_COMMITTED, commit(store, second));
    }

    private static void commitAfterRepresentativeCleanup(ZLinkLocationRepository store) {
        var fixture = new Fixture(store);
        fixture.prepare(1, fixture.captured, fixture.target).join();
        var second = fixture.prepare(2, fixture.read(PRIMARY), fixture.target).join();
        assertEquals(ZLinkAggregateCommitResult.COMMITTED, commit(store, second));
        replaceRepresentativeRelocation(fixture, null).toCompletableFuture().join();
        var steady = fixture.read(PRIMARY);
        assertNull(steady.relocation());
        assertUnchangedByCommitRetry(fixture, second, steady);

        var next = nextRelocation(steady);
        replaceRepresentativeRelocation(fixture, next).toCompletableFuture().join();
        var moving = fixture.read(PRIMARY);
        assertEquals(next, moving.relocation());
        assertUnchangedByCommitRetry(fixture, second, moving);

        removeProgress(store);
        assertEquals(ZLinkAggregateCommitResult.STALE, commit(store, second));
    }

    private static void assertUnchangedByCommitRetry(
            Fixture fixture,
            ZLinkAggregateRelocationCoordinator.Prepared prepared,
            ZLinkAuthoritySnapshot before) {
        assertAll(
                () ->
                        assertEquals(
                                ZLinkAggregateCommitResult.ALREADY_COMMITTED,
                                commit(fixture.store, prepared)),
                () -> assertEquals(before.storeVersion(), fixture.read(PRIMARY).storeVersion()),
                () ->
                        assertEquals(
                                before.authorityOwnerGeneration(),
                                fixture.read(PRIMARY).authorityOwnerGeneration()),
                () -> assertEquals(before.relocation(), fixture.read(PRIMARY).relocation()));
    }

    private static void lostCommitReplyAfterCleanup(ZLinkLocationRepository store) {
        var intercepted = ZLinkAggregateRelocationCoordinatorTestAccess.interceptingStore(store);
        var fixture = new Fixture(intercepted);
        fixture.prepare(1, fixture.captured, fixture.target).join();
        var second = fixture.prepare(2, fixture.read(PRIMARY), fixture.target).join();
        var lost = new IllegalStateException("commit reply lost");
        ZLinkAggregateRelocationCoordinatorTestAccess.interceptCommit(
                fixture.coordinator,
                submit ->
                        submit.get()
                                .thenCompose(
                                        result -> {
                                            assertEquals(
                                                    ZLinkAggregateCommitResult.COMMITTED, result);
                                            return replaceRepresentativeRelocation(fixture, null)
                                                    .thenCompose(
                                                            ignored ->
                                                                    CompletableFuture.failedFuture(
                                                                            lost));
                                        }));
        var published = fixture.coordinator.commit(second, List.of(), OPEN).toCompletableFuture();
        assertNull(fixture.read(PRIMARY).relocation());
        assertEquals(FENCE, published.join().fence());

        var next = nextRelocation(fixture.read(PRIMARY));
        replaceRepresentativeRelocation(fixture, next).toCompletableFuture().join();
        ZLinkAggregateRelocationCoordinatorTestAccess.interceptCommit(
                fixture.coordinator, ignored -> CompletableFuture.failedFuture(lost));
        assertEquals(
                FENCE,
                fixture.coordinator
                        .commit(second, List.of(), OPEN)
                        .toCompletableFuture()
                        .join()
                        .fence());
        assertEquals(next, fixture.read(PRIMARY).relocation());

        var wrongDigest = second.inventoryDigest();
        wrongDigest[0] ^= 1;
        var mismatched =
                new ZLinkAggregateRelocationCoordinator.Prepared(
                        second.fence(),
                        second.request(),
                        wrongDigest,
                        second.representativeAuthority());
        var rejectedDigest =
                fixture.coordinator.commit(mismatched, List.of(), OPEN).toCompletableFuture();
        assertSame(lost, assertThrows(CompletionException.class, rejectedDigest::join).getCause());

        removeProgress(store);
        var rejected = fixture.coordinator.commit(second, List.of(), OPEN).toCompletableFuture();
        assertSame(lost, assertThrows(CompletionException.class, rejected::join).getCause());
    }

    private static ZLinkAuthorityRelocation nextRelocation(ZLinkAuthoritySnapshot steady) {
        return ZLinkAuthorityRelocation.preparing(
                steady, steady, new UUID(0, 99), "00".repeat(32), 1);
    }

    private static CompletionStage<Void> replaceRepresentativeRelocation(
            Fixture fixture, ZLinkAuthorityRelocation relocation) {
        return fixture.store
                .read(PRIMARY, OPEN)
                .thenCompose(
                        read -> {
                            var current = assertInstanceOf(ZLinkAuthoritySnapshot.class, read);
                            return fixture.store.compareExchange(
                                    PRIMARY,
                                    new ZLinkAuthorityExpectFound(current.storeVersion()),
                                    ZLinkAuthorityPut.relocation(current.payload(), relocation),
                                    OPEN);
                        })
                .thenAccept(result -> assertInstanceOf(ZLinkAuthorityStored.class, result));
    }

    private static void removeProgress(ZLinkLocationRepository store) {
        var progress = store.readAggregateProgress(FENCE, OPEN).toCompletableFuture().join();
        assertTrue(
                store.removeAggregateProgress(FENCE, progress.orElseThrow().storeVersion(), OPEN)
                        .toCompletableFuture()
                        .join());
    }

    private static ZLinkAggregateCommitResult commit(
            ZLinkLocationRepository store, ZLinkAggregateRelocationCoordinator.Prepared prepared) {
        return store.commitAggregate(
                        FENCE,
                        List.of(),
                        OPEN,
                        PRIMARY,
                        prepared.request().targetAttemptGeneration(),
                        prepared.expectedStoreVersion(PRIMARY))
                .toCompletableFuture()
                .join();
    }
}
