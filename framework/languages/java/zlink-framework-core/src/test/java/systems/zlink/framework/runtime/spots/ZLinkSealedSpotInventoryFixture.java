package systems.zlink.framework.runtime.spots;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;

import static systems.zlink.framework.runtime.spots.ZLinkSealedActorInventoryFixture.traceInventory;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.locationprovider.ZLinkLocationStore;
import systems.zlink.framework.locations.ZLinkActivationConcurrency;
import systems.zlink.framework.locations.ZLinkCapacityUsage;
import systems.zlink.framework.locations.ZLinkMeshNodeObjectRole;
import systems.zlink.framework.locations.ZLinkObjectCapability;
import systems.zlink.framework.locations.ZLinkObjectMaintenancePolicyKind;
import systems.zlink.framework.locations.ZLinkPageRequest;
import systems.zlink.framework.locations.ZLinkPlacementCapacity;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.host.ZLinkFrameworkRuntimeState;
import systems.zlink.framework.runtime.internal.backend.ZLinkInternalMeshNode;
import systems.zlink.framework.runtime.internal.binding.spot.MeshNodeState;
import systems.zlink.framework.runtime.internal.binding.spot.MeshNodeStatus;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateFence;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityRestore;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthoritySnapshot;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationOwnerToken;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationRepository;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationWriteIntent;
import systems.zlink.framework.runtime.internal.locations.ZLinkMeshNodeDescriptor;
import systems.zlink.framework.runtime.internal.locations.ZLinkMeshNodeDescriptorKey;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectCommitResult;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectReservationRequest;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectReserved;
import systems.zlink.framework.runtime.internal.locations.ZLinkOwnerLeaseClaimed;
import systems.zlink.framework.runtime.internal.locations.ZLinkPlacementCapacityBundle;
import systems.zlink.framework.runtime.internal.locations.ZLinkProviderLocationRepository;
import systems.zlink.framework.runtime.internal.locations.ZLinkSpotTypeCapacityDelta;
import systems.zlink.framework.runtime.internal.locations.ZLinkStoreCancellation;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceRelocationEnvelopeCodec;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryLocationStore;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryProviderLocationStore;
import systems.zlink.framework.runtime.locations.ZLinkServiceAuthorityPayloadCodec;
import systems.zlink.framework.runtime.protocol.ServiceWireConstants;
import systems.zlink.framework.runtime.protocol.ServiceWirePilotCodec;

import java.io.IOException;
import java.io.UncheckedIOException;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Proxy;
import java.time.Duration;
import java.time.Instant;
import java.util.List;
import java.util.Map;
import java.util.Optional;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.IntConsumer;

final class ZLinkSealedSpotInventoryFixture {
    static final String STABLE_TYPE = "relocatable-spot";
    static final String ACTOR_TYPE = "actor-type";
    static final ZLinkPlacementCapacityBundle CAPACITY =
            new ZLinkPlacementCapacityBundle(
                    0,
                    1,
                    Optional.of(
                            new ZLinkSpotTypeCapacityDelta(
                                    ZLinkPlacementObjectKind.USER_SPOT, STABLE_TYPE, 1)));

    static final Instant STAGE_DEADLINE = Instant.parse("2100-01-01T00:00:00Z");
    static final ZLinkStoreCancellation OPEN = () -> false;
    static final AtomicReference<IntConsumer> canonicalControlHook = new AtomicReference<>();
    static final java.time.Clock CLOCK =
            java.time.Clock.fixed(Instant.parse("2026-11-08T00:00:00Z"), java.time.ZoneOffset.UTC);

    enum StoreKind {
        IN_MEMORY,
        PROVIDER
    }

    record RelocationStore(
            ZLinkLocationStore store,
            ZLinkLocationRepository locations,
            String targetEntry,
            List<String> inventoryOperations) {}

    static RelocationStore relocationStore(StoreKind kind) {
        return switch (kind) {
            case PROVIDER -> {
                var store = new ZLinkInMemoryProviderLocationStore(CLOCK);
                var inventoryOperations = new CopyOnWriteArrayList<String>();
                yield new RelocationStore(
                        store,
                        new ZLinkProviderLocationRepository(
                                traceInventory(store, inventoryOperations)),
                        "approved-target-entry",
                        inventoryOperations);
            }
            case IN_MEMORY -> {
                var store = new ZLinkInMemoryLocationStore(CLOCK);
                yield new RelocationStore(store, store, "target-entry", List.of());
            }
        };
    }

    private ZLinkSealedSpotInventoryFixture() {}

    static ZLinkLocationOwnerToken claimOwner(ZLinkLocationRepository locations, String ownerId) {
        return assertInstanceOf(
                        ZLinkOwnerLeaseClaimed.class,
                        locations
                                .claimOwnerLease(ownerId, Duration.ofMinutes(5))
                                .toCompletableFuture()
                                .join())
                .token();
    }

    static void publish(
            ZLinkLocationRepository locations,
            RoutingId rid,
            long generation,
            ZLinkLocationOwnerToken owner,
            String entry) {
        locations
                .updateMeshNode(
                        descriptor(rid, generation, owner, entry),
                        ZLinkLocationWriteIntent.NEW_CLAIM)
                .toCompletableFuture()
                .join();
    }

    static ZLinkAuthoritySnapshot commitSource(
            ZLinkLocationRepository locations,
            ZLinkPlacementObjectKind kind,
            String key,
            String stableType,
            RoutingId rid,
            ZLinkLocationOwnerToken owner,
            byte[] payload,
            ZLinkPlacementCapacityBundle bundle) {
        var reservation =
                assertInstanceOf(
                                ZLinkObjectReserved.class,
                                locations
                                        .reserve(
                                                new ZLinkObjectReservationRequest(
                                                        kind,
                                                        key,
                                                        stableType,
                                                        "creation-root",
                                                        new byte[32],
                                                        32,
                                                        new ZLinkMeshNodeDescriptorKey("mesh", rid),
                                                        11,
                                                        owner,
                                                        payload,
                                                        bundle),
                                                OPEN)
                                        .toCompletableFuture()
                                        .join())
                        .reservation();
        assertEquals(
                ZLinkObjectCommitResult.COMMITTED,
                locations.commit(reservation, payload, OPEN).toCompletableFuture().join());
        return assertInstanceOf(
                ZLinkAuthoritySnapshot.class,
                locations.read(key, OPEN).toCompletableFuture().join());
    }

    static boolean isPreparation(java.lang.reflect.Method method, Object[] args) {
        return method.getName().equals("prepareAggregate")
                || method.getName().equals("compareExchange")
                        && args[2] instanceof ZLinkAuthorityRestore.Prepared;
    }

    static ZLinkLocationRepository observeAuthority(
            ZLinkLocationRepository locations,
            java.util.function.BiConsumer<java.lang.reflect.Method, Object[]> observer) {
        return (ZLinkLocationRepository)
                Proxy.newProxyInstance(
                        ZLinkLocationRepository.class.getClassLoader(),
                        new Class<?>[] {ZLinkLocationRepository.class},
                        (proxy, method, args) -> {
                            observer.accept(method, args);
                            try {
                                return method.invoke(locations, args);
                            } catch (InvocationTargetException failure) {
                                throw failure.getCause();
                            }
                        });
    }

    static ZLinkInternalMeshNode observePrepare(
            ZLinkInternalMeshNode node,
            java.util.function.Consumer<ZLinkCanonicalRelocationProtocol.Prepare> observer) {
        return (ZLinkInternalMeshNode)
                Proxy.newProxyInstance(
                        ZLinkInternalMeshNode.class.getClassLoader(),
                        new Class<?>[] {ZLinkInternalMeshNode.class},
                        (proxy, method, args) -> {
                            if (method.getName().equals("requestCanonicalRelocationPrepare")) {
                                observer.accept(
                                        ZLinkCanonicalRelocationProtocol.decodePrepare(
                                                (byte[]) args[1]));
                            }
                            try {
                                return method.invoke(node, args);
                            } catch (InvocationTargetException failure) {
                                throw failure.getCause();
                            }
                        });
    }

    // Tests advance only the route deadlines they explicitly capture.
    static final ZLinkCanonicalRelocationStateMachine.RetentionScheduler RETENTION =
            (deadline, cleanup) -> {};
    static final ZLinkCanonicalRelocationStateMachine.DelayScheduler DELAY = (duration, work) -> {};

    static ZLinkCanonicalRelocationStateMachine machine(
            ZLinkInternalMeshNode node,
            String entry,
            ZLinkLocationRepository locations,
            ZLinkAggregateRelocationCoordinator coordinator,
            CountingEndpoint endpoint,
            ZLinkCanonicalRelocationStateMachine.DelayScheduler delay) {
        return new ZLinkCanonicalRelocationStateMachine(
                node,
                "mesh",
                entry,
                locations,
                coordinator,
                endpoint,
                RETENTION,
                ZLinkRelocationPayloadTransfer.Options.defaults(),
                () -> 1L,
                delay);
    }

    private static final ZLinkObjectCapability USER_SPOT =
            capability(ZLinkPlacementObjectKind.USER_SPOT, STABLE_TYPE, 8);

    static ZLinkMeshNodeDescriptor descriptor(
            RoutingId rid, long generation, ZLinkLocationOwnerToken owner, String entrySpotId) {
        return canonicalDescriptor(
                rid,
                generation,
                owner,
                entrySpotId,
                List.of(capability(ZLinkPlacementObjectKind.ACTOR, ACTOR_TYPE, 0), USER_SPOT));
    }

    static ZLinkMeshNodeDescriptor spotDescriptor(
            RoutingId rid, long generation, ZLinkLocationOwnerToken owner, String entrySpotId) {
        return canonicalDescriptor(rid, generation, owner, entrySpotId, List.of(USER_SPOT));
    }

    static ZLinkMeshNodeDescriptor spotDescriptor(
            RoutingId rid,
            long generation,
            ZLinkLocationOwnerToken owner,
            int spotLimit,
            int typeLimit) {
        return descriptor(
                "mesh",
                rid,
                generation,
                owner,
                "entry",
                "tcp://127.0.0.1:" + (7_000 + generation),
                Map.of(),
                1,
                List.of(capability(ZLinkPlacementObjectKind.USER_SPOT, STABLE_TYPE, typeLimit)),
                spotLimit,
                32);
    }

    private static ZLinkMeshNodeDescriptor canonicalDescriptor(
            RoutingId rid,
            long generation,
            ZLinkLocationOwnerToken owner,
            String entrySpotId,
            List<ZLinkObjectCapability> capabilities) {
        return descriptor(
                "mesh",
                rid,
                generation,
                owner,
                entrySpotId,
                "tcp://127.0.0.1:" + (7_000 + generation),
                Map.of(),
                1,
                capabilities,
                8,
                32);
    }

    static ZLinkMeshNodeDescriptor standaloneActorDescriptor(
            String mesh,
            RoutingId rid,
            long generation,
            ZLinkLocationOwnerToken owner,
            String stableType,
            String endpoint,
            String entrySpotId,
            int messageVersion) {
        return descriptor(
                mesh,
                rid,
                generation,
                owner,
                entrySpotId,
                endpoint,
                Map.of(mesh, 100),
                messageVersion,
                List.of(capability(ZLinkPlacementObjectKind.ACTOR, stableType, 0)),
                64,
                64);
    }

    private static ZLinkObjectCapability capability(
            ZLinkPlacementObjectKind kind, String stableType, int spotLimit) {
        return new ZLinkObjectCapability(
                kind, stableType, ZLinkObjectMaintenancePolicyKind.SNAPSHOT, true, spotLimit);
    }

    private static ZLinkMeshNodeDescriptor descriptor(
            String mesh,
            RoutingId rid,
            long generation,
            ZLinkLocationOwnerToken owner,
            String entrySpotId,
            String endpoint,
            Map<String, Integer> channelWeights,
            int messageVersion,
            List<ZLinkObjectCapability> capabilities,
            int slotLimit,
            int activationLimit) {
        return new ZLinkMeshNodeDescriptor(
                mesh,
                rid,
                generation,
                1,
                endpoint,
                channelWeights,
                messageVersion,
                capabilities,
                ZLinkMeshNodeObjectRole.SERVER,
                Optional.of(entrySpotId),
                100,
                new ZLinkPlacementCapacity(
                        new ZLinkCapacityUsage(0, 0, slotLimit),
                        new ZLinkCapacityUsage(0, 0, slotLimit),
                        List.of()),
                new ZLinkActivationConcurrency(0, activationLimit),
                Optional.empty(),
                ZLinkFrameworkRuntimeState.SERVING,
                "security",
                owner.ownerId(),
                owner.leaseGeneration(),
                Instant.now());
    }

    static ZLinkMeshNodeDescriptor readDescriptor(
            ZLinkLocationRepository repository, String mesh, RoutingId rid) {
        return repository
                .listMeshNodes(mesh, ZLinkPageRequest.firstPage())
                .toCompletableFuture()
                .join()
                .items()
                .stream()
                .filter(value -> value.rid().equals(rid))
                .findFirst()
                .orElseThrow();
    }

    static byte[] authority(
            String spotId, RoutingId node, long generation, ZLinkLocationOwnerToken owner) {
        return new ZLinkServiceAuthorityPayloadCodec()
                .encodeUser(
                        ZLinkServiceAuthorityPayloadCodec.State.READY,
                        STABLE_TYPE,
                        spotId,
                        owner.ownerId(),
                        owner.leaseGeneration(),
                        "mesh",
                        node,
                        generation);
    }

    static void seal(
            ZLinkAggregateRelocationCoordinator coordinator,
            UUID relocationId,
            String key,
            ZLinkAuthoritySnapshot snapshot,
            byte[] targetAuthority,
            ZLinkStoreCancellation cancellation) {
        coordinator
                .prepareSource(
                        List.of(
                                new ZLinkAggregateRelocationCoordinator.ExpectedParticipant(
                                        key,
                                        snapshot.objectGeneration(),
                                        snapshot.authorityOwnerGeneration())),
                        key,
                        ZLinkAggregateFence.markerlessRelocation(relocationId),
                        1,
                        ignored -> targetAuthority,
                        cancellation)
                .toCompletableFuture()
                .join();
    }

    static byte[] root(
            UUID relocationId, String spotId, ZLinkAuthoritySnapshot source, byte[] state) {
        try {
            return ZLinkServiceRelocationEnvelopeCodec.encode(
                    new ServiceWirePilotCodec.RelocationEnvelopeV1(
                            relocationId.getMostSignificantBits(),
                            relocationId.getLeastSignificantBits(),
                            new ServiceWirePilotCodec.RelocationUserSpotIdentity(
                                    spotId,
                                    source.objectGeneration(),
                                    source.authorityOwnerGeneration()),
                            1,
                            List.of(
                                    new ServiceWirePilotCodec.RelocationApplicationState(
                                            1, true, state)),
                            List.of(),
                            List.of(),
                            List.of(),
                            List.of()));
        } catch (IOException failure) {
            throw new UncheckedIOException(failure);
        }
    }

    static ZLinkCanonicalRelocationStateMachine.TargetAttempt targetAttempt(
            ZLinkCanonicalRelocationStateMachine machine, ZLinkSpotRetireControl.Fence fence) {
        var targets = machine.targets;
        var attempt = targets.get(ZLinkCanonicalRelocationStateMachine.Fence.from(fence));
        return attempt != null ? attempt : targets.values().stream().findFirst().orElse(null);
    }

    static ZLinkInternalMeshNode node(
            RoutingId localRid,
            long generation,
            AtomicReference<ZLinkCanonicalRelocationStateMachine> peer,
            List<Integer> commands) {
        return node(
                localRid,
                generation,
                peer,
                commands,
                new AtomicReference<>(MeshNodeState.READY),
                CompletableFuture.completedFuture(null),
                new CopyOnWriteArrayList<>());
    }

    static ZLinkInternalMeshNode node(
            RoutingId localRid,
            long generation,
            AtomicReference<ZLinkCanonicalRelocationStateMachine> peer,
            List<Integer> commands,
            AtomicReference<MeshNodeState> state,
            CompletableFuture<Void> sessionRoute,
            List<Map.Entry<RoutingId, Long>> securedRoutes) {
        return node(
                localRid,
                generation,
                peer,
                commands,
                state,
                sessionRoute,
                securedRoutes,
                new CopyOnWriteArrayList<>());
    }

    static ZLinkInternalMeshNode node(
            RoutingId localRid,
            long generation,
            AtomicReference<ZLinkCanonicalRelocationStateMachine> peer,
            List<Integer> commands,
            AtomicReference<MeshNodeState> state,
            CompletableFuture<Void> sessionRoute,
            List<Map.Entry<RoutingId, Long>> securedRoutes,
            List<Integer> replies) {
        return (ZLinkInternalMeshNode)
                Proxy.newProxyInstance(
                        ZLinkInternalMeshNode.class.getClassLoader(),
                        new Class<?>[] {ZLinkInternalMeshNode.class},
                        (proxy, method, args) ->
                                switch (method.getName()) {
                                    case "secureSessionOwnerRoute" -> {
                                        securedRoutes.add(
                                                Map.entry((RoutingId) args[0], (Long) args[1]));
                                        yield sessionRoute;
                                    }
                                    case "observePeerRoute" ->
                                            new ZLinkInternalMeshNode.PeerRouteObservation(1, true);
                                    case "onStateChanged", "onPeerStateChanged" -> {
                                        ((Runnable)
                                                        args[
                                                                method.getName()
                                                                                .equals(
                                                                                        "onPeerStateChanged")
                                                                        ? 1
                                                                        : 0])
                                                .run();
                                        yield (AutoCloseable) () -> {};
                                    }
                                    case "status" ->
                                            new MeshNodeStatus(
                                                    state.get(),
                                                    localRid,
                                                    "mesh",
                                                    "",
                                                    generation,
                                                    1,
                                                    0,
                                                    1,
                                                    1,
                                                    0,
                                                    0,
                                                    0,
                                                    0,
                                                    0,
                                                    0);
                                    case "requestCanonicalRelocationPrepare" -> {
                                        byte[] encoded = (byte[]) args[1];
                                        commands.add(Byte.toUnsignedInt(encoded[3]));
                                        var physical =
                                                peer.get()
                                                        .apply(
                                                                localRid,
                                                                1L,
                                                                ServiceWireConstants
                                                                        .COMMAND_RELOCATION_PREPARE,
                                                                encoded);
                                        ((CompletableFuture<Void>) args[3]).complete(null);
                                        yield physical.thenApply(
                                                reply -> {
                                                    int command = Byte.toUnsignedInt(reply[3]);
                                                    replies.add(command);
                                                    IntConsumer hook = canonicalControlHook.get();
                                                    if (hook != null) hook.accept(command);
                                                    return reply;
                                                });
                                    }
                                    case "sendCanonicalRelocationControl" -> {
                                        byte[] encoded = (byte[]) args[1];
                                        int command = Byte.toUnsignedInt(encoded[3]);
                                        commands.add(command);
                                        IntConsumer hook = canonicalControlHook.get();
                                        if (hook != null) {
                                            hook.accept(command);
                                        }
                                        yield peer.get().apply(localRid, command, encoded);
                                    }
                                    default ->
                                            throw new UnsupportedOperationException(
                                                    method.getName());
                                });
    }

    static class CountingEndpoint implements ZLinkSpotRetireControl.TargetEndpoint {
        final AtomicInteger staged = new AtomicInteger();
        final AtomicInteger aborted = new AtomicInteger();
        final AtomicInteger published = new AtomicInteger();
        final AtomicInteger relayed = new AtomicInteger();
        final AtomicReference<ZLinkSpotRetireControl.StageRequest> lastStaged =
                new AtomicReference<>();
        Runnable onPublish;

        @Override
        public CompletionStage<Void> stage(ZLinkSpotRetireControl.StageRequest request) {
            staged.incrementAndGet();
            lastStaged.set(request);
            return CompletableFuture.completedFuture(null);
        }

        @Override
        public CompletionStage<Void> publish(ZLinkSpotRetireControl.StageRequest request) {
            published.incrementAndGet();
            if (onPublish != null) {
                onPublish.run();
            }
            return CompletableFuture.completedFuture(null);
        }

        @Override
        public CompletionStage<Void> stageRelayedRecord(
                ZLinkSpotRetireControl.StageRequest request, byte[] frozenRecord) {
            assertArrayEquals(new byte[] {1, 2, 3}, frozenRecord);
            relayed.incrementAndGet();
            return CompletableFuture.completedFuture(null);
        }

        @Override
        public CompletionStage<Void> abort(ZLinkSpotRetireControl.StageRequest request) {
            aborted.incrementAndGet();
            return CompletableFuture.completedFuture(null);
        }
    }
}
