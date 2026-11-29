package systems.zlink.framework.runtime.spots;

import static systems.zlink.framework.runtime.spots.ZLinkSealedActorInventoryFixture.actorRoot;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.*;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.contracts.errors.ZlinkRequestException;
import systems.zlink.contracts.sockets.RequestResult;
import systems.zlink.framework.locationprovider.ZLinkLocationStore;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.internal.backend.ZLinkInternalMeshNode;
import systems.zlink.framework.runtime.internal.binding.spot.MeshNodeState;
import systems.zlink.framework.runtime.internal.binding.spot.MeshNodeStatus;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityExpectFound;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityPut;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthoritySnapshot;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationOwnerToken;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationRepository;
import systems.zlink.framework.runtime.internal.locations.ZLinkPlacementCapacityBundle;
import systems.zlink.framework.runtime.locations.ZLinkActorAuthorityPayloadCodec;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;
import systems.zlink.framework.runtime.protocol.ServiceWireConstants;

import java.lang.reflect.Proxy;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

final class ZLinkStandaloneActorRelocationFixture {
    static ZLinkStandaloneActorRelocationFixture fixture() {
        return fixture(new CountingEndpoint());
    }

    static ZLinkStandaloneActorRelocationFixture fixtureWithTransientPrepareDisconnect() {
        return fixture(new CountingEndpoint(), true);
    }

    /** Builds a source and target with a committed Actor authority ready for PREPARE. */
    static ZLinkStandaloneActorRelocationFixture fixture(CountingEndpoint endpoint) {
        return fixture(endpoint, false);
    }

    static ZLinkStandaloneActorRelocationFixture fixture(
            CountingEndpoint endpoint, boolean disconnectFirstPrepare) {
        return fixture(endpoint, disconnectFirstPrepare, null, null);
    }

    static ZLinkStandaloneActorRelocationFixture fixture(
            CountingEndpoint endpoint,
            boolean disconnectFirstPrepare,
            CompletableFuture<Void> sessionRoute,
            List<Runnable> routeDeadlines) {
        return fixture(endpoint, disconnectFirstPrepare, sessionRoute, routeDeadlines, null);
    }

    static ZLinkStandaloneActorRelocationFixture fixture(
            CountingEndpoint endpoint,
            boolean disconnectFirstPrepare,
            CompletableFuture<Void> sessionRoute,
            List<Runnable> routeDeadlines,
            java.util.function.BooleanSupplier targetAdmissionSealed) {
        return fixture(
                endpoint,
                disconnectFirstPrepare,
                sessionRoute,
                routeDeadlines,
                targetAdmissionSealed,
                java.util.function.UnaryOperator.identity());
    }

    static ZLinkStandaloneActorRelocationFixture fixture(
            CountingEndpoint endpoint,
            boolean disconnectFirstPrepare,
            CompletableFuture<Void> sessionRoute,
            List<Runnable> routeDeadlines,
            java.util.function.BooleanSupplier targetAdmissionSealed,
            java.util.function.UnaryOperator<ZLinkInternalMeshNode> decorateSource) {
        return new ZLinkStandaloneActorRelocationFixture(
                endpoint,
                disconnectFirstPrepare,
                sessionRoute,
                routeDeadlines,
                targetAdmissionSealed,
                decorateSource,
                RoutingId.from("target-node"),
                "target-owner",
                StoreKind.IN_MEMORY);
    }

    static ZLinkStandaloneActorRelocationFixture standaloneFixture(
            RoutingId targetRid, String targetOwnerId) {
        return standaloneFixture(targetRid, targetOwnerId, StoreKind.PROVIDER);
    }

    static ZLinkStandaloneActorRelocationFixture standaloneFixture(
            RoutingId targetRid, String targetOwnerId, StoreKind storeKind) {
        return new ZLinkStandaloneActorRelocationFixture(
                new CountingEndpoint(),
                false,
                null,
                null,
                null,
                java.util.function.UnaryOperator.identity(),
                targetRid,
                targetOwnerId,
                storeKind);
    }

    final RoutingId sourceRid;
    final RoutingId targetRid;
    final String actorId;
    final String authorityKey;
    final ZLinkLocationOwnerToken sourceOwner;
    final ZLinkLocationOwnerToken targetOwner;
    final ZLinkAuthoritySnapshot sourceSnapshot;
    final UUID relocationId;
    final ZLinkCanonicalRelocationStateMachine source;
    final ZLinkCanonicalRelocationStateMachine target;
    final CountingEndpoint endpoint;
    final List<Integer> sourceCommands;
    final List<Integer> targetCommands;
    final AtomicReference<MeshNodeState> targetState;
    final CompletableFuture<Void> routeWaitStarted;
    final List<Map.Entry<RoutingId, Long>> securedRoutes;
    final AtomicReference<ZLinkCanonicalRelocationProtocol.Prepare> sentPrepare;
    final AtomicInteger prepareInvocations = new AtomicInteger();
    final List<Map.Entry<String, byte[]>> sourcePhaseWrites;
    final List<String> inventoryOperations;
    final ZLinkAggregateRelocationCoordinator coordinator;
    final AtomicReference<ZLinkAuthoritySnapshot> captured;
    final String targetEntry;
    final ZLinkLocationStore store;
    final ZLinkLocationRepository locations;

    private ZLinkStandaloneActorRelocationFixture(
            CountingEndpoint endpoint,
            boolean disconnectFirstPrepare,
            CompletableFuture<Void> sessionRoute,
            List<Runnable> routeDeadlines,
            java.util.function.BooleanSupplier targetAdmissionSealed,
            java.util.function.UnaryOperator<ZLinkInternalMeshNode> decorateSource,
            RoutingId targetRid,
            String targetOwnerId,
            StoreKind storeKind) {
        RoutingId sourceRid = RoutingId.from("source-node");
        String actorId = "actor-a";
        String authorityKey = ZLinkAuthorityKeyCodec.actor(actorId);
        var backing = relocationStore(storeKind);
        var locations = backing.locations();
        String targetEntry = backing.targetEntry();
        var sourceOwner = claimOwner(locations, "source-owner");
        var targetOwner = claimOwner(locations, targetOwnerId);
        publish(locations, sourceRid, 11, sourceOwner, "source-entry");
        publish(locations, targetRid, 12, targetOwner, targetEntry);
        var sourceSnapshot =
                commitSource(
                        locations,
                        ZLinkPlacementObjectKind.ACTOR,
                        authorityKey,
                        ACTOR_TYPE,
                        sourceRid,
                        sourceOwner,
                        actorAuthority(actorId, sourceRid, sourceOwner),
                        ZLinkPlacementCapacityBundle.actor(1));
        var sourcePhaseWrites = new CopyOnWriteArrayList<Map.Entry<String, byte[]>>();
        var tracedLocations =
                observeAuthority(
                        locations,
                        (method, args) -> {
                            if (isPreparation(method, args)) {
                                prepareInvocations.incrementAndGet();
                            }
                            if (method.getName().equals("compareExchange")
                                    && args[1] instanceof ZLinkAuthorityExpectFound expected
                                    && args[2] instanceof ZLinkAuthorityPut put) {
                                sourcePhaseWrites.add(
                                        Map.entry(expected.storeVersion(), put.payload()));
                            }
                        });
        var coordinator = new ZLinkAggregateRelocationCoordinator(tracedLocations);
        UUID relocationId = UUID.randomUUID();
        ZLinkSealedActorInventoryFixture.seal(
                coordinator, relocationId, authorityKey, sourceSnapshot, OPEN);
        AtomicReference<ZLinkCanonicalRelocationStateMachine> source = new AtomicReference<>();
        AtomicReference<ZLinkCanonicalRelocationStateMachine> target = new AtomicReference<>();
        var sourceCommands = new CopyOnWriteArrayList<Integer>();
        var targetCommands = new CopyOnWriteArrayList<Integer>();
        var targetState = new AtomicReference<>(MeshNodeState.READY);
        var routeWaitStarted = new CompletableFuture<Void>();
        var securedRoutes = new CopyOnWriteArrayList<Map.Entry<RoutingId, Long>>();
        ZLinkInternalMeshNode sourceNode =
                disconnectFirstPrepare
                        ? requestReplyNode(sourceRid, 11, target, sourceCommands)
                        : node(
                                sourceRid,
                                11,
                                target,
                                sourceCommands,
                                new AtomicReference<>(MeshNodeState.READY),
                                CompletableFuture.completedFuture(null),
                                new CopyOnWriteArrayList<>(),
                                targetCommands);
        sourceNode = decorateSource.apply(sourceNode);
        var sentPrepare = new AtomicReference<ZLinkCanonicalRelocationProtocol.Prepare>();
        var captured = new AtomicReference<ZLinkAuthoritySnapshot>();
        sourceNode =
                observePrepare(
                        sourceNode,
                        prepare -> {
                            sentPrepare.set(prepare);
                            captured.set(
                                    (ZLinkAuthoritySnapshot)
                                            locations
                                                    .read(authorityKey, OPEN)
                                                    .toCompletableFuture()
                                                    .join());
                        });
        source.set(
                machine(
                        sourceNode,
                        "source-entry",
                        locations,
                        coordinator,
                        new CountingEndpoint(),
                        DELAY));
        var targetNode =
                node(
                        targetRid,
                        12,
                        source,
                        targetCommands,
                        targetState,
                        sessionRoute == null
                                ? CompletableFuture.completedFuture(null)
                                : sessionRoute,
                        securedRoutes);
        target.set(
                targetAdmissionSealed == null
                        ? machine(
                                targetNode,
                                targetEntry,
                                locations,
                                coordinator,
                                endpoint,
                                routeDeadlines == null
                                        ? DELAY
                                        : (duration, work) -> {
                                            routeDeadlines.add(work);
                                            routeWaitStarted.complete(null);
                                        })
                        : new ZLinkCanonicalRelocationStateMachine(
                                targetNode,
                                "mesh",
                                targetEntry,
                                locations,
                                coordinator,
                                endpoint,
                                RETENTION,
                                ZLinkRelocationPayloadTransfer.Options.defaults(),
                                targetAdmissionSealed));
        this.sourceRid = sourceRid;
        this.targetRid = targetRid;
        this.actorId = actorId;
        this.authorityKey = authorityKey;
        this.sourceOwner = sourceOwner;
        this.targetOwner = targetOwner;
        this.sourceSnapshot = sourceSnapshot;
        this.relocationId = relocationId;
        this.source = source.get();
        this.target = target.get();
        this.endpoint = endpoint;
        this.sourceCommands = sourceCommands;
        this.targetCommands = targetCommands;
        this.targetState = targetState;
        this.routeWaitStarted = routeWaitStarted;
        this.securedRoutes = securedRoutes;
        this.sentPrepare = sentPrepare;
        this.sourcePhaseWrites = sourcePhaseWrites;
        this.inventoryOperations = backing.inventoryOperations();
        this.coordinator = coordinator;
        this.captured = captured;
        this.targetEntry = targetEntry;
        this.store = backing.store();
        this.locations = locations;
    }

    ZLinkSpotRetireControl.StageRequest boundRequest() {
        return boundRequest(13);
    }

    ZLinkSpotRetireControl.StageRequest boundRequest(long sessionOwnerGeneration) {
        var base = request(new byte[] {1});
        byte[] root =
                actorRoot(
                        relocationId,
                        actorId,
                        sourceSnapshot,
                        new byte[] {1},
                        null,
                        List.of(
                                new systems.zlink.framework.runtime.protocol.ServiceWirePilotCodec
                                        .RelocationSessionBinding(
                                        1,
                                        RoutingId.from("session-owner").toBytes(),
                                        sessionOwnerGeneration,
                                        "session-owner-id",
                                        1,
                                        RoutingId.from("session").toBytes(),
                                        1)));
        return new ZLinkSpotRetireControl.StageRequest(
                base.fence(),
                base.sourceNodeRid(),
                base.sourceNodeGeneration(),
                base.sourceOwnerId(),
                base.sourceOwnerLeaseGeneration(),
                base.targetNodeRid(),
                base.targetNodeGeneration(),
                base.targetOwnerId(),
                base.targetOwnerLeaseGeneration(),
                base.meshName(),
                base.spotId(),
                base.stableType(),
                base.instanceSpot(),
                base.restoreSpotSnapshot(),
                root,
                base.participants(),
                List.of());
    }

    byte[] root(byte[] applicationState) {
        return actorRoot(relocationId, actorId, sourceSnapshot, applicationState, null, List.of());
    }

    ZLinkSpotRetireControl.StageRequest request(byte[] applicationState) {
        return request(applicationState, 1);
    }

    ZLinkSpotRetireControl.StageRequest request(
            byte[] applicationState, long targetAttemptGeneration) {
        return request(applicationState, targetAttemptGeneration, 0L);
    }

    ZLinkSpotRetireControl.StageRequest requestWithAdvertisedLimit(
            byte[] applicationState, long advertisedReceiveChunkLimitBytes) {
        return request(applicationState, 1, advertisedReceiveChunkLimitBytes);
    }

    private ZLinkSpotRetireControl.StageRequest request(
            byte[] applicationState,
            long targetAttemptGeneration,
            long advertisedReceiveChunkLimitBytes) {
        return new ZLinkSpotRetireControl.StageRequest(
                new ZLinkSpotRetireControl.Fence(relocationId, targetAttemptGeneration),
                sourceRid,
                11,
                sourceOwner.ownerId(),
                sourceOwner.leaseGeneration(),
                targetRid,
                12,
                targetOwner.ownerId(),
                targetOwner.leaseGeneration(),
                "mesh",
                "target-entry",
                ACTOR_TYPE,
                false,
                true,
                root(applicationState),
                List.of(
                        new ZLinkSpotRetireControl.ParticipantFence(
                                authorityKey,
                                ZLinkPlacementObjectKind.ACTOR.value(),
                                actorId,
                                ACTOR_TYPE,
                                true,
                                sourceSnapshot.objectGeneration(),
                                sourceSnapshot.authorityOwnerGeneration())),
                List.of(),
                advertisedReceiveChunkLimitBytes);
    }

    private static byte[] actorAuthority(
            String actorId, RoutingId sourceRid, ZLinkLocationOwnerToken sourceOwner) {
        return new ZLinkActorAuthorityPayloadCodec()
                .encode(
                        ZLinkActorAuthorityPayloadCodec.State.READY,
                        ACTOR_TYPE,
                        actorId,
                        "source-entry",
                        1,
                        1,
                        sourceOwner.ownerId(),
                        sourceOwner.leaseGeneration(),
                        "mesh",
                        sourceRid,
                        11);
    }

    private static ZLinkInternalMeshNode requestReplyNode(
            RoutingId localRid,
            long generation,
            AtomicReference<ZLinkCanonicalRelocationStateMachine> peer,
            List<Integer> commands) {
        MeshNodeStatus status =
                new MeshNodeStatus(
                        MeshNodeState.READY,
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
        AtomicInteger prepareRequests = new AtomicInteger();
        return (ZLinkInternalMeshNode)
                Proxy.newProxyInstance(
                        ZLinkInternalMeshNode.class.getClassLoader(),
                        new Class<?>[] {ZLinkInternalMeshNode.class},
                        (proxy, method, args) ->
                                switch (method.getName()) {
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
                                    case "status" -> status;
                                    case "requestCanonicalRelocationPrepare" -> {
                                        byte[] encoded = (byte[]) args[1];
                                        commands.add(Byte.toUnsignedInt(encoded[3]));
                                        CompletionStage<byte[]> reply =
                                                peer.get()
                                                        .apply(
                                                                localRid,
                                                                1L,
                                                                ServiceWireConstants
                                                                        .COMMAND_RELOCATION_PREPARE,
                                                                encoded);
                                        ((CompletableFuture<Void>) args[3]).complete(null);
                                        if (prepareRequests.incrementAndGet() == 1) {
                                            // The request was admitted and the target owns its
                                            // stage, but the selected pair disappears before the
                                            // callback can expose READY to the source.
                                            yield reply.thenCompose(
                                                    ignored ->
                                                            CompletableFuture.failedFuture(
                                                                    new ZlinkRequestException(
                                                                            RequestResult
                                                                                    .NOT_CONNECTED)));
                                        }
                                        yield reply;
                                    }
                                    case "sendCanonicalRelocationControl" -> {
                                        byte[] encoded = (byte[]) args[1];
                                        int command = Byte.toUnsignedInt(encoded[3]);
                                        commands.add(command);
                                        yield peer.get().apply(localRid, command, encoded);
                                    }
                                    default ->
                                            throw new UnsupportedOperationException(
                                                    method.getName());
                                });
    }
}
