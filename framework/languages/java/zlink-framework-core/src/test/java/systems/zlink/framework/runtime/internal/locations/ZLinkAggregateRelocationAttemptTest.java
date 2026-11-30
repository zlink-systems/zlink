package systems.zlink.framework.runtime.internal.locations;

import static org.junit.jupiter.api.Assertions.assertAll;
import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import org.junit.jupiter.api.RepeatedTest;
import org.junit.jupiter.api.Test;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.locationprovider.ZLinkLocationStore;
import systems.zlink.framework.locationprovider.ZLinkStoreKey;
import systems.zlink.framework.locationprovider.ZLinkStorePut;
import systems.zlink.framework.locationprovider.ZLinkStoreReadResult;
import systems.zlink.framework.locationprovider.ZLinkStoreScanRequest;
import systems.zlink.framework.locationprovider.ZLinkStoreScanResult;
import systems.zlink.framework.locationprovider.ZLinkStoreWriteRequest;
import systems.zlink.framework.locationprovider.ZLinkStoreWriteResult;
import systems.zlink.framework.locations.ZLinkObjectCapability;
import systems.zlink.framework.locations.ZLinkObjectMaintenancePolicyKind;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.locations.ZLinkActorAuthorityPayloadCodec;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryLocationStore;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryProviderLocationStore;
import systems.zlink.framework.runtime.locations.ZLinkServiceAuthorityPayloadCodec;
import systems.zlink.framework.spots.ZLinkSpotKind;

import java.time.Duration;
import java.time.Instant;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.atomic.AtomicBoolean;

final class ZLinkAggregateRelocationAttemptTest {
    static final ZLinkStoreCancellation OPEN = () -> false;
    static final ZLinkAggregateFence FENCE = new ZLinkAggregateFence(new UUID(0, 9), 1);
    static final String PRIMARY = ZLinkAuthorityKeyCodec.spot("attempt-a");
    static final String MEMBER = ZLinkAuthorityKeyCodec.actor("attempt-b");

    @RepeatedTest(20)
    void provider() {
        exercise(
                () ->
                        new ZLinkProviderLocationRepository(
                                new ZLinkInMemoryProviderLocationStore()));
    }

    @RepeatedTest(20)
    void inMemory() {
        exercise(ZLinkInMemoryLocationStore::new);
    }

    @Test
    void providerCommitLosesToAttemptReplacementAfterReadingTheRepresentative() {
        var provider = new PausedCommitProvider();
        var fixture = new Fixture(new ZLinkProviderLocationRepository(provider));
        var first = fixture.prepare(1, fixture.captured, fixture.target).join();
        var observed = fixture.read(PRIMARY);
        provider.pauseNextMarkerWrite.set(true);
        var staleCommit = fixture.coordinator.commit(first, List.of(), OPEN).toCompletableFuture();
        try {
            CompletableFuture.anyOf(provider.entered, staleCommit).join();
            assertTrue(provider.entered.isDone());
            var second = fixture.prepare(2, observed, fixture.target).join();
            provider.resume.complete(null);
            assertConflict(staleCommit::join);
            fixture.coordinator.commit(second, List.of(), OPEN).toCompletableFuture().join();
        } finally {
            provider.resume.complete(null);
        }
    }

    private static final class PausedCommitProvider implements ZLinkLocationStore {
        private final ZLinkInMemoryProviderLocationStore delegate =
                new ZLinkInMemoryProviderLocationStore();
        private final AtomicBoolean pauseNextMarkerWrite = new AtomicBoolean();
        private final CompletableFuture<Void> entered = new CompletableFuture<>();
        private final CompletableFuture<Void> resume = new CompletableFuture<>();

        @Override
        public CompletionStage<ZLinkStoreReadResult> read(
                ZLinkStoreKey key,
                systems.zlink.framework.locationprovider.ZLinkStoreCancellation cancellation) {
            return delegate.read(key, cancellation);
        }

        @Override
        public CompletionStage<ZLinkStoreScanResult> scan(
                ZLinkStoreScanRequest request,
                systems.zlink.framework.locationprovider.ZLinkStoreCancellation cancellation) {
            return delegate.scan(request, cancellation);
        }

        @Override
        public CompletionStage<ZLinkStoreWriteResult> write(
                ZLinkStoreWriteRequest request,
                systems.zlink.framework.locationprovider.ZLinkStoreCancellation cancellation) {
            if (request.mutations().stream()
                            .anyMatch(
                                    mutation ->
                                            mutation instanceof ZLinkStorePut put
                                                    && put.key()
                                                            .equals(
                                                                    ZLinkProviderAuthorityRepository
                                                                            .aggregateKey(FENCE)))
                    && pauseNextMarkerWrite.compareAndSet(true, false)) {
                entered.complete(null);
                return resume.thenCompose(ignored -> delegate.write(request, cancellation));
            }
            return delegate.write(request, cancellation);
        }
    }

    private static void exercise(java.util.function.Supplier<ZLinkLocationRepository> store) {
        assertAll(
                () -> replacesAttemptAndFencesCommit(new Fixture(store.get())),
                () -> onePrepareWinsTheSameStoreVersion(new Fixture(store.get())),
                () -> rejectsDifferentTarget(new Fixture(store.get())),
                () -> {
                    var fixture = new Fixture(store.get());
                    assertConflict(
                            () -> fixture.prepare(2, fixture.captured, fixture.target).join());
                });
    }

    private static void replacesAttemptAndFencesCommit(Fixture fixture) {
        var first = fixture.prepare(1, fixture.captured, fixture.target).join();
        var observed = fixture.read(PRIMARY);
        var member = fixture.read(MEMBER);
        var inventory =
                fixture.store
                        .readAggregateInventory(FENCE, first.inventoryDigest(), OPEN)
                        .toCompletableFuture()
                        .join();
        var restored =
                fixture.coordinator
                        .readCapturedAuthority(
                                FENCE.aggregateId(),
                                PRIMARY,
                                fixture.owner,
                                fixture.target.rid(),
                                fixture.target.lifecycleGeneration(),
                                OPEN)
                        .toCompletableFuture()
                        .join();
        assertEquals(observed.storeVersion(), restored.snapshot().storeVersion());
        assertConflict(() -> fixture.prepare(3, observed, fixture.target).join());
        var second = fixture.prepare(2, observed, fixture.target).join();

        assertAll(
                () -> assertEquals(2, attemptOf(fixture.read(PRIMARY))),
                () -> assertEquals(member.storeVersion(), fixture.read(MEMBER).storeVersion()),
                () -> assertEquals(member.relocation(), fixture.read(MEMBER).relocation()),
                () -> assertArrayEquals(first.inventoryDigest(), second.inventoryDigest()),
                () -> {
                    var after =
                            fixture.store
                                    .readAggregateInventory(FENCE, second.inventoryDigest(), OPEN)
                                    .toCompletableFuture()
                                    .join();
                    assertEquals(inventory.size(), after.size());
                    for (int index = 0; index < inventory.size(); index++) {
                        assertEquals(
                                inventory.get(index).expectedStoreVersion(),
                                after.get(index).expectedStoreVersion());
                        assertArrayEquals(
                                inventory.get(index).authorityPayload(),
                                after.get(index).authorityPayload());
                        assertArrayEquals(
                                inventory.get(index).membershipMutation(),
                                after.get(index).membershipMutation());
                    }
                },
                () ->
                        assertConflict(
                                () ->
                                        fixture.coordinator
                                                .commit(first, List.of(), OPEN)
                                                .toCompletableFuture()
                                                .join()));
        fixture.coordinator.commit(second, List.of(), OPEN).toCompletableFuture().join();
        assertEquals(2, attemptOf(fixture.read(PRIMARY)));
        assertConflict(
                () ->
                        fixture.coordinator
                                .commit(first, List.of(), OPEN)
                                .toCompletableFuture()
                                .join());
    }

    private static void onePrepareWinsTheSameStoreVersion(Fixture fixture) {
        fixture.prepare(1, fixture.captured, fixture.target).join();
        var observed = fixture.read(PRIMARY);
        var start = new CompletableFuture<Void>();
        var left = start.thenComposeAsync(ignored -> fixture.prepare(2, observed, fixture.target));
        var right = start.thenComposeAsync(ignored -> fixture.prepare(2, observed, fixture.target));
        start.complete(null);
        var first = left.handle((prepared, failure) -> failure).join();
        var second = right.handle((prepared, failure) -> failure).join();
        assertEquals(1, (first == null ? 1 : 0) + (second == null ? 1 : 0));
        assertInstanceOf(
                ZLinkAggregateRelocationCoordinator.AuthorityConflictException.class,
                (first == null ? second : first).getCause());
        assertEquals(2, attemptOf(fixture.read(PRIMARY)));
    }

    private static void rejectsDifferentTarget(Fixture fixture) {
        fixture.prepare(1, fixture.captured, fixture.target).join();
        var observed = fixture.read(PRIMARY);
        assertAll(
                () -> assertConflict(() -> fixture.prepare(2, observed, fixture.other).join()),
                () ->
                        assertConflict(
                                () ->
                                        fixture.coordinator
                                                .readCapturedAuthority(
                                                        FENCE.aggregateId(),
                                                        PRIMARY,
                                                        fixture.owner,
                                                        fixture.other.rid(),
                                                        fixture.other.lifecycleGeneration(),
                                                        OPEN)
                                                .toCompletableFuture()
                                                .join()),
                () -> assertEquals(1, attemptOf(fixture.read(PRIMARY))));
    }

    private static long attemptOf(ZLinkAuthoritySnapshot authority) {
        return Long.parseLong(authority.relocation().target().path("attemptGeneration").asText());
    }

    private static void assertConflict(org.junit.jupiter.api.function.Executable operation) {
        var failure = assertThrows(CompletionException.class, operation);
        assertInstanceOf(
                ZLinkAggregateRelocationCoordinator.AuthorityConflictException.class,
                failure.getCause());
    }

    static final class Fixture {
        final ZLinkLocationRepository store;
        final ZLinkAggregateRelocationCoordinator coordinator;
        private final ZLinkLocationOwnerToken owner;
        final ZLinkMeshNodeDescriptor target;
        private final ZLinkMeshNodeDescriptor other;
        final ZLinkAuthoritySnapshot captured;
        private final List<ZLinkAggregateRelocationCoordinator.SealedParticipant> inventory;

        Fixture(ZLinkLocationRepository store) {
            this.store = store;
            coordinator = new ZLinkAggregateRelocationCoordinator(store);
            owner =
                    assertInstanceOf(
                                    ZLinkOwnerLeaseClaimed.class,
                                    store.claimOwnerLease("attempt-owner", Duration.ofHours(1))
                                            .toCompletableFuture()
                                            .join())
                            .token();
            target = descriptor("attempt-target");
            other = descriptor("attempt-other");
            List<ZLinkAggregateRelocationCoordinator.ExpectedParticipant> expected =
                    List.of(createSpot(), createActor());
            coordinator
                    .prepareSource(
                            expected, PRIMARY, FENCE, 1, ZLinkAuthoritySnapshot::payload, OPEN)
                    .toCompletableFuture()
                    .join();
            captured =
                    coordinator
                            .captureSource(expected, PRIMARY, FENCE, 1, OPEN)
                            .toCompletableFuture()
                            .join();
            inventory =
                    coordinator
                            .readSealedInventory(
                                    FENCE, new ZLinkAuthorityEntry(PRIMARY, captured), OPEN)
                            .toCompletableFuture()
                            .join();
        }

        private ZLinkMeshNodeDescriptor descriptor(String rid) {
            var descriptor =
                    ZLinkProviderAuthorityRepositoryTest.capacityDescriptor(
                            owner,
                            "game",
                            RoutingId.from(rid),
                            8,
                            List.of(
                                    capability(ZLinkPlacementObjectKind.USER_SPOT),
                                    capability(ZLinkPlacementObjectKind.ACTOR)));
            assertEquals(
                    ZLinkLocationWriteStatus.STORED,
                    store.updateMeshNode(descriptor, ZLinkLocationWriteIntent.NEW_CLAIM)
                            .toCompletableFuture()
                            .join()
                            .status());
            return descriptor;
        }

        private static ZLinkObjectCapability capability(ZLinkPlacementObjectKind kind) {
            return new ZLinkObjectCapability(
                    kind,
                    "room",
                    ZLinkObjectMaintenancePolicyKind.DISABLED,
                    false,
                    kind == ZLinkPlacementObjectKind.ACTOR ? 0 : 8);
        }

        private ZLinkAggregateRelocationCoordinator.ExpectedParticipant createSpot() {
            byte[] payload =
                    new ZLinkServiceAuthorityPayloadCodec()
                            .encodeUser(
                                    ZLinkServiceAuthorityPayloadCodec.State.READY,
                                    "room",
                                    "attempt-a",
                                    owner.ownerId(),
                                    owner.leaseGeneration(),
                                    target.meshName(),
                                    target.rid(),
                                    target.lifecycleGeneration());
            return create(
                    ZLinkProviderAuthorityRepositoryTest.capacityRequest(PRIMARY, target, owner),
                    payload);
        }

        private ZLinkAggregateRelocationCoordinator.ExpectedParticipant createActor() {
            var request =
                    new ZLinkObjectReservationRequest(
                            ZLinkPlacementObjectKind.ACTOR,
                            MEMBER,
                            "room",
                            "inline-v1:test",
                            new byte[32],
                            4,
                            new ZLinkMeshNodeDescriptorKey(target.meshName(), target.rid()),
                            target.lifecycleGeneration(),
                            owner,
                            new byte[] {1},
                            ZLinkPlacementCapacityBundle.actor(1));
            byte[] payload =
                    new ZLinkActorAuthorityPayloadCodec()
                            .encode(
                                    ZLinkActorAuthorityPayloadCodec.State.READY,
                                    "room",
                                    "attempt-b",
                                    "attempt-a",
                                    read(PRIMARY).objectGeneration(),
                                    ZLinkSpotKind.USER.value(),
                                    owner.ownerId(),
                                    owner.leaseGeneration(),
                                    target.meshName(),
                                    target.rid(),
                                    target.lifecycleGeneration());
            return create(request, payload);
        }

        private ZLinkAggregateRelocationCoordinator.ExpectedParticipant create(
                ZLinkObjectReservationRequest request, byte[] payload) {
            var reservation =
                    assertInstanceOf(
                                    ZLinkObjectReserved.class,
                                    store.reserve(request, OPEN).toCompletableFuture().join())
                            .reservation();
            var terminal =
                    new ZLinkCreationOperationTerminal(
                            new ZLinkCreationOperationIdentity(
                                    target.rid(),
                                    target.lifecycleGeneration(),
                                    1,
                                    request.objectKind() == ZLinkPlacementObjectKind.ACTOR ? 2 : 1),
                            reservation,
                            ZLinkCreationTerminalState.CREATED,
                            payload,
                            Instant.now().plusSeconds(300));
            assertEquals(
                    ZLinkObjectCommitResult.COMMITTED,
                    store.commit(reservation, payload, terminal, OPEN)
                            .toCompletableFuture()
                            .join());
            var key = request.authorityKey();
            var snapshot = read(key);
            return new ZLinkAggregateRelocationCoordinator.ExpectedParticipant(
                    key, snapshot.objectGeneration(), snapshot.authorityOwnerGeneration());
        }

        ZLinkAuthoritySnapshot read(String key) {
            return assertInstanceOf(
                    ZLinkAuthoritySnapshot.class,
                    store.read(key, OPEN).toCompletableFuture().join());
        }

        CompletableFuture<ZLinkAggregateRelocationCoordinator.Prepared> prepare(
                long number, ZLinkAuthoritySnapshot observed, ZLinkMeshNodeDescriptor descriptor) {
            var participants =
                    inventory.stream()
                            .map(
                                    inventoryEntry -> {
                                        var entry = inventoryEntry.authority();
                                        var row = entry.snapshot();
                                        return new ZLinkAggregateRelocationCoordinator.Participant(
                                                entry.key(),
                                                row.allocation().objectKind(),
                                                row.objectGeneration(),
                                                row.authorityOwnerGeneration(),
                                                inventoryEntry.expectedStoreVersion(),
                                                inventoryEntry.ownerTransition(),
                                                inventoryEntry.authorityPayload(),
                                                inventoryEntry.membershipMutation(),
                                                entry.key().equals(PRIMARY)
                                                        ? observed.storeVersion()
                                                        : inventoryEntry.expectedStoreVersion());
                                    })
                            .toList();
            var request =
                    new ZLinkAggregateRelocationCoordinator.Request(
                            FENCE.aggregateId(),
                            FENCE.aggregateGeneration(),
                            number,
                            participants,
                            ZLinkProviderAuthorityRepositoryTest.goldenRoot(),
                            new ZLinkMeshNodeDescriptorKey(descriptor.meshName(), descriptor.rid()),
                            descriptor.lifecycleGeneration(),
                            new ZLinkPlacementCapacityBundle(
                                    1,
                                    1,
                                    java.util.Optional.of(
                                            new ZLinkSpotTypeCapacityDelta(
                                                    ZLinkPlacementObjectKind.USER_SPOT,
                                                    "room",
                                                    1))),
                            owner,
                            captured.relocation().coordinatorExpectedStoreVersion());
            return coordinator.prepare(request, observed, OPEN).toCompletableFuture();
        }
    }
}
