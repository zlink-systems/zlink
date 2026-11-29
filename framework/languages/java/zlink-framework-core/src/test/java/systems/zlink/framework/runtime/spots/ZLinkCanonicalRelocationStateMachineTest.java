package systems.zlink.framework.runtime.spots;

import static org.junit.jupiter.api.Assertions.assertArrayEquals;
import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertFalse;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertNotEquals;
import static org.junit.jupiter.api.Assertions.assertNotNull;
import static org.junit.jupiter.api.Assertions.assertNull;
import static org.junit.jupiter.api.Assertions.assertSame;
import static org.junit.jupiter.api.Assertions.assertThrows;
import static org.junit.jupiter.api.Assertions.assertTrue;

import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.*;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.descriptor;
import static systems.zlink.framework.runtime.spots.ZLinkStandaloneActorRelocationFixture.*;

import org.junit.jupiter.api.Test;
import org.junit.jupiter.params.ParameterizedTest;
import org.junit.jupiter.params.provider.ValueSource;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.contracts.errors.ZlinkRequestException;
import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.errors.ZLinkFrameworkException;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.internal.backend.ZLinkInternalMeshNode;
import systems.zlink.framework.runtime.internal.backend.ZLinkRequestFailureMapping;
import systems.zlink.framework.runtime.internal.binding.spot.MeshNodeState;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateFence;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityExpectFound;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthoritySnapshot;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityStored;
import systems.zlink.framework.runtime.internal.locations.ZLinkCanonicalRelocationAuthorityStateCodecTestAccess;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationOwnerToken;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationRepository;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationWriteIntent;
import systems.zlink.framework.runtime.internal.locations.ZLinkMeshNodeDescriptorKey;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectCommitResult;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectReservationRequest;
import systems.zlink.framework.runtime.internal.locations.ZLinkObjectReserved;
import systems.zlink.framework.runtime.internal.locations.ZLinkOwnerLeaseClaimed;
import systems.zlink.framework.runtime.internal.locations.ZLinkProviderLocationRepository;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceRelocationEnvelopeCodec;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;
import systems.zlink.framework.runtime.locations.ZLinkInMemoryProviderLocationStore;
import systems.zlink.framework.runtime.protocol.ServiceWireConstants;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Proxy;
import java.time.Duration;
import java.util.List;
import java.util.Map;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

final class ZLinkCanonicalRelocationStateMachineTest {
    private static final Duration PREPARE_REPLY_WAIT = Duration.ofSeconds(3);

    @Test
    void sourcePhaseCasPrecedesPrepareWithoutChangingApplicationPayload() {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        fixture.source
                .stage(
                        fixture.targetRid,
                        fixture.request(new byte[] {1}),
                        Duration.ofSeconds(2),
                        STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        assertEquals(
                2,
                fixture.sourcePhaseWrites.size(),
                "Preparing and Captured require authority CAS before PREPARE");
        assertEquals(
                fixture.sourceSnapshot.storeVersion(),
                fixture.sourcePhaseWrites.getFirst().getKey());
        assertNotEquals(
                fixture.sourcePhaseWrites.getFirst().getKey(),
                fixture.sourcePhaseWrites.getLast().getKey());
        for (var write : fixture.sourcePhaseWrites)
            assertArrayEquals(fixture.sourceSnapshot.payload(), write.getValue());
        assertEquals(
                fixture.sourceSnapshot.storeVersion(),
                fixture.sentPrepare.get().coordinator().expectedAuthorityStoreVersion());
        assertEquals(1, fixture.endpoint.staged.get());
        assertEquals(0, fixture.endpoint.published.get());
    }

    @Test
    void boundRelocationWithNoPriorPeerWaitsForNativeAdmissionAndFirstPushSucceeds()
            throws Exception {
        try (var nativeRoute =
                new systems.zlink.framework.runtime.binding.ZLinkNativeSessionRouteFixture()) {
            var ready = nativeRoute.routeReady();
            assertFalse(ready.isDone());
            var deadlines = new java.util.ArrayList<Runnable>();
            ZLinkStandaloneActorRelocationFixture f =
                    fixture(new CountingEndpoint(), false, ready, deadlines);
            var request = f.boundRequest(nativeRoute.sessionOwnerGeneration());
            var staged =
                    f.source
                            .stage(f.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                            .toCompletableFuture();
            f.routeWaitStarted.join();
            assertEquals(
                    List.of(
                            Map.entry(
                                    RoutingId.from("session-owner"),
                                    nativeRoute.sessionOwnerGeneration())),
                    f.securedRoutes);
            assertFalse(staged.isDone());
            assertFalse(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
            nativeRoute.connect();
            staged.get(5, java.util.concurrent.TimeUnit.SECONDS);
            assertTrue(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
            f.source
                    .publish(f.targetRid, request.fence(), Duration.ofSeconds(2))
                    .toCompletableFuture()
                    .join();
            assertEquals(1, f.endpoint.published.get());
            nativeRoute.firstPush();
        }
    }

    @Test
    void boundRelocationWithholdsReadyUntilSessionOwnerRouteIsReady() throws Exception {
        var route = new CompletableFuture<Void>();
        var deadlines = new java.util.ArrayList<Runnable>();
        ZLinkStandaloneActorRelocationFixture f =
                fixture(new CountingEndpoint(), false, route, deadlines);
        var staged =
                f.source
                        .stage(f.targetRid, f.boundRequest(), Duration.ofSeconds(2), STAGE_DEADLINE)
                        .toCompletableFuture();
        f.routeWaitStarted.join();
        assertEquals(1, f.endpoint.staged.get());
        assertEquals(List.of(Map.entry(RoutingId.from("session-owner"), 13L)), f.securedRoutes);
        var carriedPrepare = targetAttempt(f.target, f.boundRequest().fence()).prepare();
        assertEquals(
                STAGE_DEADLINE.toEpochMilli(),
                carriedPrepare.deadlineUnixMs(),
                "command 40 must carry the source deadline unchanged");
        assertFalse(staged.isDone(), "relay-ready must wait for the Session owner route");
        assertFalse(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
        assertEquals(0, f.prepareInvocations.get());
        route.complete(null);
        staged.join();
        assertEquals(1, f.prepareInvocations.get());
        assertTrue(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
        assertEquals(
                0, f.endpoint.published.get(), "route readiness alone must not commit or publish");
    }

    @Test
    void sourceDeadlineFailsRouteWaitAndDiscardsStaging() {
        var route = new CompletableFuture<Void>();
        var deadlines = new java.util.ArrayList<Runnable>();
        var endpoint = new CountingEndpoint();
        ZLinkStandaloneActorRelocationFixture f = fixture(endpoint, false, route, deadlines);
        var staged =
                f.source
                        .stage(f.targetRid, f.boundRequest(), Duration.ofSeconds(2), STAGE_DEADLINE)
                        .toCompletableFuture();
        f.routeWaitStarted.join();
        assertFalse(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
        assertFalse(staged.isDone());
        assertEquals(
                0,
                f.prepareInvocations.get(),
                "route waiting must not prepare aggregate authority");
        assertEquals(1, deadlines.size());
        deadlines.get(0).run();
        var failure = assertThrows(java.util.concurrent.CompletionException.class, staged::join);
        var timeout =
                assertInstanceOf(java.util.concurrent.TimeoutException.class, failure.getCause());
        var classified = assertInstanceOf(ZLinkFrameworkException.class, timeout.getCause());
        assertEquals(ZLinkFrameworkErrorKind.DEADLINE_EXCEEDED, classified.kind());
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_WORKER_TIMED_OUT,
                ZLinkRequestFailureMapping.causeCode(classified));
        assertTrue(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_FAILED));
        assertEquals(1, endpoint.aborted.get());
        assertTrue(route.isCancelled(), "deadline must remove the outstanding route observation");
        assertEquals(0, endpoint.published.get());
        assertEquals(
                0,
                f.prepareInvocations.get(),
                "route deadline must leave aggregate authority unprepared");
    }

    @Test
    void targetAdmissionSealCancelsOutstandingSessionRouteObservation() {
        var route = new CompletableFuture<Void>();
        var deadlines = new java.util.ArrayList<Runnable>();
        ZLinkStandaloneActorRelocationFixture f =
                fixture(new CountingEndpoint(), false, route, deadlines);
        var staged =
                f.source
                        .stage(f.targetRid, f.boundRequest(), Duration.ofSeconds(2), STAGE_DEADLINE)
                        .toCompletableFuture();
        f.routeWaitStarted.join();
        assertFalse(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
        assertFalse(staged.isDone());
        f.target.sealAcceptedTargetRelocations().toCompletableFuture().join();
        assertTrue(route.isCancelled());
        assertThrows(java.util.concurrent.CompletionException.class, staged::join);
        assertTrue(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_FAILED));
        assertEquals(1, f.endpoint.aborted.get());
        assertFalse(f.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_READY));
    }

    @Test
    void targetDrainWaitsForAdmissionResourceCleanup() throws Exception {
        var cleanupEntered = new CompletableFuture<Void>();
        var cleanup = new CompletableFuture<Void>();
        CountingEndpoint endpoint =
                new CountingEndpoint() {
                    @Override
                    public CompletionStage<Void> endPrepare(UUID relocationId) {
                        cleanupEntered.complete(null);
                        return cleanup;
                    }
                };
        ZLinkStandaloneActorRelocationFixture fixture = fixture(endpoint);
        var request = fixture.request(new byte[] {1});
        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        var publishing =
                fixture.source.publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2));
        cleanupEntered.get(2, java.util.concurrent.TimeUnit.SECONDS);
        var drain = fixture.target.awaitAcceptedTargetRelocations().toCompletableFuture();
        try {
            assertThrows(
                    java.util.concurrent.TimeoutException.class,
                    () -> drain.get(100, java.util.concurrent.TimeUnit.MILLISECONDS),
                    "the target owns its resources until terminal cleanup finishes");
        } finally {
            cleanup.complete(null);
        }
        drain.get(2, java.util.concurrent.TimeUnit.SECONDS);
        publishing.toCompletableFuture().get(2, java.util.concurrent.TimeUnit.SECONDS);
    }

    @Test
    void targetDrainWaitsForAcceptedPublication() {
        var publicationEntered = new CompletableFuture<Void>();
        CompletableFuture<Void> publication = new CompletableFuture<>();
        CountingEndpoint endpoint =
                new CountingEndpoint() {
                    @Override
                    public CompletionStage<Void> publish(
                            ZLinkSpotRetireControl.StageRequest request) {
                        super.publish(request);
                        publicationEntered.complete(null);
                        return publication;
                    }
                };
        ZLinkStandaloneActorRelocationFixture fixture = fixture(endpoint);
        ZLinkSpotRetireControl.StageRequest request = fixture.request(new byte[] {1});

        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        CompletionStage<Void> publishing =
                fixture.source.publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2));
        CompletionStage<Void> drain = fixture.target.awaitAcceptedTargetRelocations();

        publicationEntered.join();
        assertEquals(1, endpoint.published.get());
        assertFalse(drain.toCompletableFuture().isDone(), "accepted publication must hold drain");
        publication.complete(null);
        publishing.toCompletableFuture().join();
        drain.toCompletableFuture().join();
    }

    @Test
    void drainingTargetRepliesFailedWithoutAdmittingPrepare() throws Exception {
        assertTargetRefusesPrepare(false);
    }

    @Test
    void hostSealedServingTargetRepliesFailedWithoutAdmittingPrepare() throws Exception {
        assertTargetRefusesPrepare(true);
    }

    private void assertTargetRefusesPrepare(boolean hostSealed) throws Exception {
        var drains =
                new systems.zlink.framework.runtime.internal.drain.ZLinkMeshDrainCoordinator(
                        List.of("mesh"));
        ZLinkStandaloneActorRelocationFixture fixture =
                fixture(new CountingEndpoint(), false, null, null, () -> drains.isSealed("mesh"));
        var request = fixture.request(new byte[] {1});
        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        var accepted = targetAttempt(fixture.target, request.fence()).prepare();
        if (hostSealed) drains.sealAll();
        else fixture.targetState.set(MeshNodeState.DRAINING);
        var late =
                new ZLinkCanonicalRelocationProtocol.Prepare(
                        UUID.randomUUID(),
                        accepted.targetAttemptGeneration(),
                        accepted.coordinator(),
                        accepted.target(),
                        accepted.initiatorRole(),
                        accepted.object(),
                        accepted.sourceNodeRid(),
                        accepted.sourceNodeGeneration(),
                        accepted.manifest(),
                        accepted.applicationVersion(),
                        accepted.deadlineUnixMs());
        byte[] encoded = ZLinkCanonicalRelocationProtocol.encodePrepare(late);

        byte[] reply =
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                2L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                encoded)
                        .toCompletableFuture()
                        .get(
                                PREPARE_REPLY_WAIT.toMillis(),
                                java.util.concurrent.TimeUnit.MILLISECONDS);
        var failed = ZLinkCanonicalRelocationProtocol.decodeFailed(reply);
        assertEquals(late.id(), failed.id());
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_ROUTE_NOT_CONNECTED, failed.failureCode());
        assertEquals(1, fixture.endpoint.staged.get());

        fixture.target
                .apply(
                        fixture.sourceRid,
                        null,
                        ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                        encoded)
                .toCompletableFuture()
                .join();
        assertTrue(fixture.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_FAILED));

        ZLinkStandaloneActorRelocationFixture rejectedSource = fixture();
        rejectedSource.targetState.set(MeshNodeState.DRAINING);
        RuntimeException sourceFailure =
                assertThrows(
                        RuntimeException.class,
                        () ->
                                rejectedSource
                                        .source
                                        .stage(
                                                rejectedSource.targetRid,
                                                rejectedSource.request(new byte[] {1}),
                                                Duration.ofSeconds(2),
                                                STAGE_DEADLINE)
                                        .toCompletableFuture()
                                        .join());
        ZLinkFrameworkException frameworkFailure =
                assertInstanceOf(ZLinkFrameworkException.class, sourceFailure.getCause());
        assertEquals(ZLinkFrameworkErrorKind.UNAVAILABLE, frameworkFailure.kind());
        assertEquals(0, rejectedSource.endpoint.staged.get());
        fixture.target.sealAcceptedTargetRelocations().toCompletableFuture().join();
    }

    @Test
    void prepareReadyAndOneWayCutoverAreTheOnlyAttemptTransitions() {
        RoutingId sourceRid = RoutingId.from("source-node");
        RoutingId targetRid = RoutingId.from("target-node");
        String spotId = "aggregate-room";
        String authorityKey = ZLinkAuthorityKeyCodec.spot(spotId);
        var locations =
                new ZLinkProviderLocationRepository(new ZLinkInMemoryProviderLocationStore());
        ZLinkLocationOwnerToken sourceOwner =
                assertInstanceOf(
                                ZLinkOwnerLeaseClaimed.class,
                                locations
                                        .claimOwnerLease("source-owner", Duration.ofMinutes(5))
                                        .toCompletableFuture()
                                        .join())
                        .token();
        ZLinkLocationOwnerToken targetOwner =
                assertInstanceOf(
                                ZLinkOwnerLeaseClaimed.class,
                                locations
                                        .claimOwnerLease("target-owner", Duration.ofMinutes(5))
                                        .toCompletableFuture()
                                        .join())
                        .token();
        locations
                .updateMeshNode(
                        descriptor(sourceRid, 11, sourceOwner, "source-entry"),
                        ZLinkLocationWriteIntent.NEW_CLAIM)
                .toCompletableFuture()
                .join();
        locations
                .updateMeshNode(
                        descriptor(targetRid, 12, targetOwner, "target-entry"),
                        ZLinkLocationWriteIntent.NEW_CLAIM)
                .toCompletableFuture()
                .join();
        byte[] sourceAuthority =
                ZLinkSealedSpotInventoryFixture.authority(spotId, sourceRid, 11, sourceOwner);
        var reservation =
                assertInstanceOf(
                                ZLinkObjectReserved.class,
                                locations
                                        .reserve(
                                                new ZLinkObjectReservationRequest(
                                                        ZLinkPlacementObjectKind.USER_SPOT,
                                                        authorityKey,
                                                        ZLinkSealedSpotInventoryFixture.STABLE_TYPE,
                                                        "creation-root",
                                                        new byte[32],
                                                        32,
                                                        new ZLinkMeshNodeDescriptorKey(
                                                                "mesh", sourceRid),
                                                        11,
                                                        sourceOwner,
                                                        sourceAuthority,
                                                        ZLinkSealedSpotInventoryFixture.CAPACITY),
                                                OPEN)
                                        .toCompletableFuture()
                                        .join())
                        .reservation();
        assertEquals(
                ZLinkObjectCommitResult.COMMITTED,
                locations.commit(reservation, sourceAuthority, OPEN).toCompletableFuture().join());
        ZLinkAuthoritySnapshot sourceSnapshot =
                assertInstanceOf(
                        ZLinkAuthoritySnapshot.class,
                        locations.read(authorityKey, OPEN).toCompletableFuture().join());
        AtomicInteger commitAttempts = new AtomicInteger();
        ZLinkLocationRepository retryingLocations =
                (ZLinkLocationRepository)
                        Proxy.newProxyInstance(
                                ZLinkLocationRepository.class.getClassLoader(),
                                new Class<?>[] {ZLinkLocationRepository.class},
                                (proxy, method, args) -> {
                                    if (method.getName().equals("commitAggregate")
                                            && commitAttempts.getAndIncrement() == 0) {
                                        return CompletableFuture.failedFuture(
                                                new IllegalStateException(
                                                        "transient Location Store failure"));
                                    }
                                    try {
                                        return method.invoke(locations, args);
                                    } catch (InvocationTargetException failure) {
                                        throw failure.getCause();
                                    }
                                });
        var coordinator = new ZLinkAggregateRelocationCoordinator(retryingLocations);
        UUID relocationId = UUID.randomUUID();
        byte[] targetAuthority =
                ZLinkSealedSpotInventoryFixture.authority(spotId, targetRid, 12, targetOwner);
        ZLinkSealedSpotInventoryFixture.seal(
                coordinator, relocationId, authorityKey, sourceSnapshot, targetAuthority, OPEN);
        byte[] root =
                ZLinkSealedSpotInventoryFixture.root(
                        relocationId, spotId, sourceSnapshot, new byte[] {1});
        AtomicReference<ZLinkCanonicalRelocationStateMachine> source = new AtomicReference<>();
        AtomicReference<ZLinkCanonicalRelocationStateMachine> target = new AtomicReference<>();
        var sourceCommands = new CopyOnWriteArrayList<Integer>();
        var targetCommands = new CopyOnWriteArrayList<Integer>();
        CountingEndpoint endpoint = new CountingEndpoint();
        source.set(
                new ZLinkCanonicalRelocationStateMachine(
                        node(
                                sourceRid,
                                11,
                                target,
                                sourceCommands,
                                new AtomicReference<>(MeshNodeState.READY),
                                CompletableFuture.completedFuture(null),
                                new CopyOnWriteArrayList<>(),
                                targetCommands),
                        "mesh",
                        "source-entry",
                        retryingLocations,
                        coordinator,
                        new CountingEndpoint()));
        target.set(
                new ZLinkCanonicalRelocationStateMachine(
                        node(targetRid, 12, source, targetCommands),
                        "mesh",
                        "target-entry",
                        retryingLocations,
                        coordinator,
                        endpoint));
        var request =
                new ZLinkSpotRetireControl.StageRequest(
                        new ZLinkSpotRetireControl.Fence(relocationId, 1),
                        sourceRid,
                        11,
                        sourceOwner.ownerId(),
                        sourceOwner.leaseGeneration(),
                        targetRid,
                        12,
                        targetOwner.ownerId(),
                        targetOwner.leaseGeneration(),
                        "mesh",
                        spotId,
                        ZLinkSealedSpotInventoryFixture.STABLE_TYPE,
                        false,
                        true,
                        root,
                        List.of(
                                new ZLinkSpotRetireControl.ParticipantFence(
                                        authorityKey,
                                        ZLinkPlacementObjectKind.USER_SPOT.value(),
                                        spotId,
                                        ZLinkSealedSpotInventoryFixture.STABLE_TYPE,
                                        true,
                                        sourceSnapshot.objectGeneration(),
                                        sourceSnapshot.authorityOwnerGeneration())),
                        List.of());

        source.get()
                .stage(targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        source.get()
                .relay(targetRid, request.fence(), new byte[] {1, 2, 3}, Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();
        source.get()
                .publish(targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();

        assertEquals(
                List.of(
                        ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                        ServiceWireConstants.COMMAND_RELOCATION_STATE,
                        ServiceWireConstants.COMMAND_RELOCATION_DATA,
                        ServiceWireConstants.COMMAND_RELOCATION_CUTOVER),
                sourceCommands);
        assertEquals(List.of(ServiceWireConstants.COMMAND_RELOCATION_READY), targetCommands);
        assertEquals(1, endpoint.staged.get());
        assertEquals(1, endpoint.published.get());
        assertEquals(1, endpoint.relayed.get());
        assertEquals(
                2,
                commitAttempts.get(),
                "the target retries the same CAS fence after a retryable failure");
        ZLinkAuthoritySnapshot published =
                assertInstanceOf(
                        ZLinkAuthoritySnapshot.class,
                        locations.read(authorityKey, OPEN).toCompletableFuture().join());
        assertEquals(
                targetOwner.ownerId(),
                published.ownerId(),
                "only the target command handler performs the owner CAS");
    }

    /**
     * Spec 15 §4.2: the target's advertised relocation state chunk receive limit additionally
     * bounds this relocation's chunk size — proven by observing more command 52 chunks for a small
     * advertised limit than for the unadvertised (node-budget-only) baseline over an identical
     * payload.
     */
    @Test
    void advertisedReceiveChunkLimitIsAppliedAsAMinimumOnTheSourceChunkPlan() {
        byte[] payload = new byte[20];
        java.util.Arrays.fill(payload, (byte) 7);

        ZLinkStandaloneActorRelocationFixture unadvertised = fixture();
        var baselineRequest = unadvertised.requestWithAdvertisedLimit(payload, 0L);
        unadvertised
                .source
                .stage(
                        unadvertised.targetRid,
                        baselineRequest,
                        Duration.ofSeconds(2),
                        STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        long baselineChunks =
                unadvertised.sourceCommands.stream()
                        .filter(command -> command == ServiceWireConstants.COMMAND_RELOCATION_STATE)
                        .count();

        ZLinkStandaloneActorRelocationFixture advertised = fixture();
        var boundedRequest = advertised.requestWithAdvertisedLimit(payload, 4L);
        advertised
                .source
                .stage(advertised.targetRid, boundedRequest, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        long boundedChunks =
                advertised.sourceCommands.stream()
                        .filter(command -> command == ServiceWireConstants.COMMAND_RELOCATION_STATE)
                        .count();

        int rootLength = unadvertised.root(payload).length;
        long expectedBoundedChunks = (rootLength + 3) / 4;
        assertEquals(
                1,
                baselineChunks,
                "the encoded relocation root fits in one chunk under the node" + " budget alone");
        assertEquals(
                expectedBoundedChunks,
                boundedChunks,
                "a 4-byte advertised limit splits the same root into ceil(len/4)" + " chunks");
        assertTrue(
                boundedChunks > baselineChunks,
                "the advertised limit measurably increases the chunk count");
    }

    @Test
    void wireFailureCodeMapsAChecksumFailureToRelocationDataLost() {
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_RELOCATION_DATA_LOST,
                ZLinkCanonicalRelocationStateMachine.wireFailureCode(
                        new systems.zlink.framework.errors.ZLinkFrameworkException(
                                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.DATA_LOST,
                                "relocation base payload checksum differs from the "
                                        + "manifest")));
    }

    @Test
    void completedStagePublishReentrySubmitsTheRetireEndpointOnlyOnce() throws Exception {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        AtomicReference<ZLinkSpotRetireControl.Target> target = new AtomicReference<>();
        AtomicInteger publishes = new AtomicInteger();
        AtomicBoolean reentered = new AtomicBoolean();
        AtomicReference<CompletionStage<byte[]>> reentrantPublication = new AtomicReference<>();
        ZLinkSpotRetireControl.StageRequest request = fixture.request(new byte[] {1});
        byte[] publish = ZLinkSpotRetireControl.encodeFence(2, request.fence());
        ZLinkSpotRetireControl.TargetEndpoint endpoint =
                new ZLinkSpotRetireControl.TargetEndpoint() {
                    @Override
                    public CompletionStage<Void> stage(
                            ZLinkSpotRetireControl.StageRequest request) {
                        return CompletableFuture.completedFuture(null);
                    }

                    @Override
                    public CompletionStage<Void> publish(
                            ZLinkSpotRetireControl.StageRequest request) {
                        publishes.incrementAndGet();
                        if (reentered.compareAndSet(false, true)) {
                            reentrantPublication.set(
                                    target.get().handle(request.sourceNodeRid(), publish));
                        }
                        return CompletableFuture.completedFuture(null);
                    }

                    @Override
                    public CompletionStage<Void> stageRelayedRecord(
                            ZLinkSpotRetireControl.StageRequest request, byte[] frozenRecord) {
                        return CompletableFuture.completedFuture(null);
                    }

                    @Override
                    public CompletionStage<Void> abort(
                            ZLinkSpotRetireControl.StageRequest request) {
                        return CompletableFuture.completedFuture(null);
                    }
                };
        target.set(newRetireTarget(endpoint));

        target.get()
                .handle(request.sourceNodeRid(), ZLinkSpotRetireControl.encodeStage(request))
                .toCompletableFuture()
                .join();
        CompletionStage<byte[]> firstPublication =
                target.get().handle(request.sourceNodeRid(), publish);
        firstPublication.toCompletableFuture().join();
        reentrantPublication.get().toCompletableFuture().join();

        assertEquals(
                1,
                publishes.get(),
                "the completed stage's inline publish callback must observe the"
                        + " already-claimed retire publication");
        assertSame(
                firstPublication,
                reentrantPublication.get(),
                "the reentry must share the exact retire publication stage");
    }

    @Test
    void completedReadyPrefixReentryArmsOneReadyPublicationForTheFence() throws Exception {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        var request = fixture.request(new byte[] {1});
        AtomicBoolean reentered = new AtomicBoolean();
        AtomicReference<Object> reentrantPublication = new AtomicReference<>();
        CountDownLatch reenteredReady = new CountDownLatch(1);
        canonicalControlHook.set(
                command -> {
                    if (command == ServiceWireConstants.COMMAND_RELOCATION_READY
                            && reentered.compareAndSet(false, true)) {
                        reentrantPublication.set(
                                fixture.target.publishReady(
                                        targetFence(fixture.target),
                                        targetAttempt(fixture.target, request.fence()),
                                        request.sourceNodeRid()));
                        reenteredReady.countDown();
                    }
                });
        try {
            fixture.source
                    .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                    .toCompletableFuture()
                    .join();
            assertTrue(reenteredReady.await(2, java.util.concurrent.TimeUnit.SECONDS));
        } finally {
            canonicalControlHook.set(null);
        }

        assertSame(
                targetAttempt(fixture.target, request.fence()).readyPublication,
                reentrantPublication.get(),
                "the completed ready prefix must share the exact READY publication");
    }

    @Test
    void completedTargetPublishPrefixReentrySubmitsTheFenceOnlyOnce() throws Exception {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        var request = fixture.request(new byte[] {1, 2, 3});
        AtomicBoolean reentered = new AtomicBoolean();
        fixture.endpoint.onPublish =
                () -> {
                    if (reentered.compareAndSet(false, true)) {
                        fixture.target
                                .apply(
                                        request.sourceNodeRid(),
                                        ServiceWireConstants.COMMAND_RELOCATION_CUTOVER,
                                        targetAttempt(fixture.target, request.fence())
                                                .receivedCutover)
                                .toCompletableFuture()
                                .join();
                    }
                };

        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        fixture.source
                .relay(
                        fixture.targetRid,
                        request.fence(),
                        new byte[] {1, 2, 3},
                        Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();
        fixture.source
                .publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();

        assertEquals(
                1,
                fixture.endpoint.published.get(),
                "the completed target prefix must not submit the same fence twice");
    }

    @Test
    void wireFailureCodeMapsInternalFailureToTheClosestDefinedWireCode() {
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_REQUEST_FAILED,
                ZLinkCanonicalRelocationStateMachine.wireFailureCode(
                        new systems.zlink.framework.errors.ZLinkFrameworkException(
                                systems.zlink.framework.errors.ZLinkFrameworkErrorKind
                                        .INTERNAL_FAILURE,
                                "Capture/factory/restore/staging failed internally")));
    }

    @Test
    void wireFailureCodeTreatsAnUnclassifiedThrowableAsOpaqueRequestFailure() {
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_REQUEST_FAILED,
                ZLinkCanonicalRelocationStateMachine.wireFailureCode(
                        new IllegalStateException("opaque failure")));
    }

    @Test
    void wireFailureKindDecodesWorkerTimedOutToDeadlineExceeded() {
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.DEADLINE_EXCEEDED,
                ZLinkCanonicalRelocationStateMachine.wireFailureKind(
                        ServiceWireConstants.FRAMEWORK_ERROR_WORKER_TIMED_OUT));
    }

    @Test
    void wireFailureKindDecodesWorkerQueueFullToUnavailable() {
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.UNAVAILABLE,
                ZLinkCanonicalRelocationStateMachine.wireFailureKind(
                        ServiceWireConstants.FRAMEWORK_ERROR_WORKER_QUEUE_FULL));
    }

    @Test
    void wireFailureKindDecodesRelocationDataLostToDataLost() {
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.DATA_LOST,
                ZLinkCanonicalRelocationStateMachine.wireFailureKind(
                        ServiceWireConstants.FRAMEWORK_ERROR_RELOCATION_DATA_LOST));
    }

    @Test
    void wireFailureKindDecodesRequestRejectedToRejected() {
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.REJECTED,
                ZLinkCanonicalRelocationStateMachine.wireFailureKind(
                        ServiceWireConstants.FRAMEWORK_ERROR_REQUEST_REJECTED));
    }

    @Test
    void wireFailureKindFallsBackToInternalFailureForAnUnknownCode() {
        assertEquals(
                systems.zlink.framework.errors.ZLinkFrameworkErrorKind.INTERNAL_FAILURE,
                ZLinkCanonicalRelocationStateMachine.wireFailureKind(999L));
    }

    @Test
    void unregisteredAdapterTakesTheUnchangedFullPayloadPath() {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        var request = fixture.request(new byte[] {1});

        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();

        assertArrayEquals(
                fixture.root(new byte[] {1}),
                fixture.endpoint.lastStaged.get().relocationPayload());
    }

    @Test
    void preStageCleanupExceptionDoesNotSuppressTheFailedReply() {
        FailingCleanupEndpoint endpoint = new FailingCleanupEndpoint();
        ZLinkStandaloneActorRelocationFixture fixture = fixture(endpoint);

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

        assertTrue(
                fixture.targetCommands.contains(ServiceWireConstants.COMMAND_RELOCATION_FAILED),
                "the target must send FAILED even when pre-stage cleanup throws");
    }

    @Test
    void prepareAdmissionPrecedesEveryStateChunk() {
        var control = new PrepareControl(true, false);
        ZLinkStandaloneActorRelocationFixture fixture =
                fixture(new CountingEndpoint(), false, null, null, null, control::wrap);
        var staged =
                fixture.source
                        .stage(
                                fixture.targetRid,
                                fixture.request(new byte[] {1}),
                                Duration.ofSeconds(2),
                                STAGE_DEADLINE)
                        .toCompletableFuture();
        assertFalse(staged.isDone());
        assertEquals(0, control.stateChunks.get());
        control.admission.join().complete(null);
        staged.join();
        assertTrue(control.stateChunks.get() > 0);
        assertEquals(1, fixture.endpoint.staged.get());
    }

    @Test
    void prepareReplyFailureEndsStageWhileAStateChunkIsPending() {
        var control = new PrepareControl(false, true);
        ZLinkStandaloneActorRelocationFixture fixture =
                fixture(new CountingEndpoint(), false, null, null, null, control::wrap);
        var staged =
                fixture.source
                        .stage(
                                fixture.targetRid,
                                fixture.request(new byte[] {1}),
                                Duration.ofSeconds(2),
                                STAGE_DEADLINE)
                        .toCompletableFuture();
        control.chunkSubmitted.join();
        assertEquals(1, control.stateChunks.get());
        assertFalse(staged.isDone());
        var cause =
                new ZLinkFrameworkException(
                        ZLinkFrameworkErrorKind.UNAVAILABLE, "physical PREPARE reply failed");
        control.reply.completeExceptionally(cause);
        // The terminal may be delivered on another thread; a bounded wait keeps a delayed terminal
        // a failure instead of a hang, while the chunk below stays pending.
        org.junit.jupiter.api.Assertions.assertDoesNotThrow(
                () ->
                        staged.handle((ignored, failure) -> null)
                                .get(30, java.util.concurrent.TimeUnit.SECONDS),
                "a pending chunk must not delay the request terminal");
        assertSame(
                cause,
                assertThrows(java.util.concurrent.CompletionException.class, staged::join)
                        .getCause());
        assertFalse(control.chunk.isDone());
    }

    private static final class PrepareControl {
        final boolean holdAdmission;
        final boolean stallChunk;
        final CompletableFuture<CompletableFuture<Void>> admission = new CompletableFuture<>();
        final AtomicInteger stateChunks = new AtomicInteger();
        final CompletableFuture<Void> chunkSubmitted = new CompletableFuture<>();
        final CompletableFuture<byte[]> reply = new CompletableFuture<>();
        final CompletableFuture<Void> chunk = new CompletableFuture<>();

        PrepareControl(boolean holdAdmission, boolean stallChunk) {
            this.holdAdmission = holdAdmission;
            this.stallChunk = stallChunk;
        }

        ZLinkInternalMeshNode wrap(ZLinkInternalMeshNode delegate) {
            return (ZLinkInternalMeshNode)
                    Proxy.newProxyInstance(
                            ZLinkInternalMeshNode.class.getClassLoader(),
                            new Class<?>[] {ZLinkInternalMeshNode.class},
                            (proxy, method, args) -> {
                                if (method.getName().equals("requestCanonicalRelocationPrepare")) {
                                    var submitted = (CompletableFuture<Void>) args[3];
                                    admission.complete(submitted);
                                    Object[] physicalArgs = args.clone();
                                    physicalArgs[3] = new CompletableFuture<Void>();
                                    Object physical = method.invoke(delegate, physicalArgs);
                                    if (!holdAdmission) submitted.complete(null);
                                    return stallChunk ? reply : physical;
                                }
                                if (method.getName().equals("sendCanonicalRelocationControl")
                                        && Byte.toUnsignedInt(((byte[]) args[1])[3])
                                                == ServiceWireConstants.COMMAND_RELOCATION_STATE) {
                                    stateChunks.incrementAndGet();
                                    chunkSubmitted.complete(null);
                                    if (stallChunk) return chunk;
                                }
                                try {
                                    return method.invoke(delegate, args);
                                } catch (java.lang.reflect.InvocationTargetException failure) {
                                    throw failure.getCause();
                                }
                            });
        }
    }

    @Test
    void actorJoinPrepareDoesNotReplayAfterAnAdmittedRequestDisconnects() {
        ZLinkStandaloneActorRelocationFixture fixture = fixtureWithTransientPrepareDisconnect();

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
        assertInstanceOf(ZlinkRequestException.class, failure.getCause());
        assertEquals(
                1L,
                fixture.sourceCommands.stream()
                        .filter(
                                command ->
                                        command == ServiceWireConstants.COMMAND_RELOCATION_PREPARE)
                        .count());
        assertEquals(
                1, fixture.endpoint.staged.get(), "the admitted PREPARE retains its target stage");
    }

    @Test
    void targetRejectsChangedCoordinatorOwner() throws Exception {
        assertTargetCoordinatorFence("owner");
    }

    @Test
    void targetRejectsChangedCoordinatorLease() throws Exception {
        assertTargetCoordinatorFence("lease");
    }

    @Test
    void targetRejectsChangedCoordinatorBaseline() throws Exception {
        assertTargetCoordinatorFence("baseline");
    }

    @Test
    void targetAcceptsMatchingCoordinatorFence() throws Exception {
        assertTargetCoordinatorFence("matching");
    }

    @Test
    void targetRejectsChangedCoordinatorNodeRid() throws Exception {
        assertTargetCoordinatorFence("nodeRid");
    }

    @Test
    void targetRejectsChangedCoordinatorNodeGeneration() throws Exception {
        assertTargetCoordinatorFence("nodeGeneration");
    }

    @ParameterizedTest
    @ValueSource(booleans = {false, true})
    void targetAcceptsMatchingCapturedCoordinatorRecord(boolean legacy) throws Exception {
        assertCapturedCoordinatorRecord("matching", legacy);
    }

    @ParameterizedTest
    @ValueSource(booleans = {false, true})
    void targetRejectsCapturedRecordWithChangedCoordinatorBaseline(boolean legacy)
            throws Exception {
        assertCapturedCoordinatorRecord("baseline", legacy);
    }

    @ParameterizedTest
    @ValueSource(booleans = {false, true})
    void targetRejectsCapturedRecordThatIsNotCaptured(boolean legacy) throws Exception {
        assertCapturedCoordinatorRecord("phase", legacy);
    }

    @ParameterizedTest
    @ValueSource(booleans = {false, true})
    void targetRejectsCapturedRecordOfAnotherRelocation(boolean legacy) throws Exception {
        assertCapturedCoordinatorRecord("aggregate", legacy);
    }

    private void assertTargetCoordinatorFence(String changed) throws Exception {
        ZLinkStandaloneActorRelocationFixture f = fixture();
        new ZLinkAggregateRelocationCoordinator(f.locations)
                .captureSource(
                        List.of(
                                new ZLinkAggregateRelocationCoordinator.ExpectedParticipant(
                                        f.authorityKey,
                                        f.sourceSnapshot.objectGeneration(),
                                        f.sourceSnapshot.authorityOwnerGeneration())),
                        f.authorityKey,
                        new ZLinkAggregateFence(f.relocationId, 1),
                        1,
                        OPEN)
                .toCompletableFuture()
                .join();
        var request = f.request(new byte[] {1});
        var original = prepare(f, request);
        var coordinator = original.coordinator();
        var submitted =
                new ZLinkCanonicalRelocationProtocol.Prepare(
                        original.id(),
                        original.targetAttemptGeneration(),
                        new ZLinkCanonicalRelocationProtocol.Coordinator(
                                coordinator.ownerId() + (changed.equals("owner") ? "-changed" : ""),
                                coordinator.ownerLeaseGeneration()
                                        + (changed.equals("lease") ? 1 : 0),
                                changed.equals("nodeRid")
                                        ? RoutingId.from("changed-node")
                                        : coordinator.nodeRid(),
                                coordinator.nodeGeneration()
                                        + (changed.equals("nodeGeneration") ? 1 : 0),
                                coordinator.expectedAuthorityStoreVersion()
                                        + (changed.equals("baseline") ? "-changed" : "")),
                        original.target(),
                        original.initiatorRole(),
                        original.object(),
                        original.sourceNodeRid(),
                        original.sourceNodeGeneration(),
                        original.manifest(),
                        original.applicationVersion(),
                        original.deadlineUnixMs());
        assertPrepareOutcome(f, request, submitted, changed.equals("matching"), changed);
    }

    private void assertCapturedCoordinatorRecord(String variant, boolean legacy) throws Exception {
        ZLinkStandaloneActorRelocationFixture f = fixture();
        var request = f.request(new byte[] {1});
        var submitted = prepare(f, request);
        var coordinator = submitted.coordinator();
        String recordedVersion =
                coordinator.expectedAuthorityStoreVersion()
                        + (variant.equals("baseline") ? "-changed" : "");
        var current =
                assertInstanceOf(
                        ZLinkAuthoritySnapshot.class,
                        f.locations.read(f.authorityKey, OPEN).toCompletableFuture().join());
        var mutation =
                ZLinkCanonicalRelocationAuthorityStateCodecTestAccess.sourcePhaseMutation(
                        current,
                        variant.equals("aggregate") ? UUID.randomUUID() : submitted.id(),
                        variant.equals("phase") ? "preparing" : "captured",
                        submitted.applicationVersion(),
                        recordedVersion,
                        legacy,
                        current.relocation().json().path("sourceInventorySha256").asText());
        var stored =
                assertInstanceOf(
                        ZLinkAuthorityStored.class,
                        f.locations
                                .compareExchange(
                                        f.authorityKey,
                                        new ZLinkAuthorityExpectFound(current.storeVersion()),
                                        mutation,
                                        OPEN)
                                .toCompletableFuture()
                                .join());
        assertFalse(
                stored.storeVersion().equals(coordinator.expectedAuthorityStoreVersion()),
                "the Captured record is judged by its recorded version, not the snapshot version");
        assertPrepareOutcome(f, request, submitted, variant.equals("matching") && !legacy, variant);
    }

    private static void assertPrepareOutcome(
            ZLinkStandaloneActorRelocationFixture f,
            ZLinkSpotRetireControl.StageRequest request,
            ZLinkCanonicalRelocationProtocol.Prepare submitted,
            boolean accepted,
            String changed)
            throws Exception {
        var reply =
                f.target
                        .apply(
                                f.sourceRid,
                                1L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                ZLinkCanonicalRelocationProtocol.encodePrepare(submitted))
                        .toCompletableFuture();
        f.target
                .apply(
                        f.sourceRid,
                        ServiceWireConstants.COMMAND_RELOCATION_STATE,
                        ZLinkCanonicalRelocationProtocol.encodeState(
                                new ZLinkCanonicalRelocationProtocol.State(
                                        submitted.id(),
                                        submitted.targetAttemptGeneration(),
                                        submitted.coordinator(),
                                        ZLinkCanonicalRelocationProtocol.SOURCE,
                                        submitted.object(),
                                        0,
                                        request.relocationPayload())))
                .toCompletableFuture()
                .join();
        byte[] encodedReply = reply.get(5, java.util.concurrent.TimeUnit.SECONDS);
        if (accepted) {
            assertEquals(
                    submitted.id(),
                    ZLinkCanonicalRelocationProtocol.decodeReady(encodedReply).id());
            assertEquals(1, f.endpoint.staged.get());
            assertEquals(1, f.prepareInvocations.get());
        } else {
            assertEquals(
                    ServiceWireConstants.COMMAND_RELOCATION_FAILED,
                    Byte.toUnsignedInt(encodedReply[3]),
                    changed);
            assertEquals(0, f.endpoint.staged.get(), changed + " must not stage dispatch");
            assertEquals(0, f.prepareInvocations.get(), changed + " must not prepare aggregate");
        }
        assertEquals(0, f.endpoint.published.get(), "PREPARE must not publish NewOwner");
    }

    @Test
    void conflictingPrepareRepliesFailedWithoutReplacingTheOriginalStage() {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        var request = fixture.request(new byte[] {1});
        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();

        var prepare = fixture.sentPrepare.get();
        assertNotNull(prepare);
        assertPrepareConflictReply(fixture, prepare);
        byte[] exactReply =
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                3L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                ZLinkCanonicalRelocationProtocol.encodePrepare(prepare))
                        .toCompletableFuture()
                        .join();
        assertEquals(prepare.id(), ZLinkCanonicalRelocationProtocol.decodeReady(exactReply).id());
        assertEquals(1, fixture.endpoint.staged.get());
        fixture.source
                .publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();
        assertEquals(1, fixture.endpoint.published.get());
    }

    @Test
    void exactPrepareRequestAfterTargetCutoverRepliesReady() throws Exception {
        ZLinkStandaloneActorRelocationFixture fixture = fixture();
        var request = fixture.request(new byte[] {1});
        fixture.source
                .stage(fixture.targetRid, request, Duration.ofSeconds(2), STAGE_DEADLINE)
                .toCompletableFuture()
                .join();
        var prepare = fixture.sentPrepare.get();
        assertNotNull(prepare);
        byte[] encodedPrepare = ZLinkCanonicalRelocationProtocol.encodePrepare(prepare);
        fixture.source
                .publish(fixture.targetRid, request.fence(), Duration.ofSeconds(2))
                .toCompletableFuture()
                .join();

        byte[] encodedReady =
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                2L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                encodedPrepare)
                        .toCompletableFuture()
                        .join();
        var ready = ZLinkCanonicalRelocationProtocol.decodeReady(encodedReady);

        assertEquals(prepare.id(), ready.id());
        assertEquals(ZLinkCanonicalRelocationProtocol.TARGET, ready.senderRole());
        assertEquals(
                1,
                fixture.endpoint.staged.get(),
                "an exact terminal PREPARE must not stage the target again");
        assertPrepareConflictReply(fixture, prepare);
        assertEquals(1, fixture.endpoint.staged.get());
    }

    private static void assertPrepareConflictReply(
            ZLinkStandaloneActorRelocationFixture fixture,
            ZLinkCanonicalRelocationProtocol.Prepare prepare) {
        var conflicting =
                new ZLinkCanonicalRelocationProtocol.Prepare(
                        prepare.id(),
                        prepare.targetAttemptGeneration(),
                        prepare.coordinator(),
                        prepare.target(),
                        prepare.initiatorRole(),
                        prepare.object(),
                        prepare.sourceNodeRid(),
                        prepare.sourceNodeGeneration(),
                        new ZLinkCanonicalRelocationProtocol.Manifest(
                                prepare.manifest().totalLength(),
                                prepare.manifest().chunkCount(),
                                prepare.manifest().checksumCrc32c() ^ 1),
                        prepare.applicationVersion(),
                        prepare.deadlineUnixMs());
        byte[] reply =
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                2L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                ZLinkCanonicalRelocationProtocol.encodePrepare(conflicting))
                        .toCompletableFuture()
                        .join();
        var failed = ZLinkCanonicalRelocationProtocol.decodeFailed(reply);
        assertEquals(prepare.id(), failed.id());
        assertEquals(prepare.targetAttemptGeneration(), failed.targetAttemptGeneration());
        assertEquals(prepare.coordinator(), failed.coordinator());
        assertEquals(prepare.target(), failed.target());
        assertEquals(prepare.object(), failed.object());
        assertEquals(
                ServiceWireConstants.FRAMEWORK_ERROR_RELOCATION_DATA_LOST, failed.failureCode());
        var differentIdentity =
                new ZLinkCanonicalRelocationProtocol.Prepare(
                        conflicting.id(),
                        conflicting.targetAttemptGeneration(),
                        new ZLinkCanonicalRelocationProtocol.Coordinator(
                                prepare.coordinator().ownerId(),
                                prepare.coordinator().ownerLeaseGeneration(),
                                prepare.coordinator().nodeRid(),
                                prepare.coordinator().nodeGeneration(),
                                prepare.coordinator().expectedAuthorityStoreVersion()
                                        + "-different"),
                        conflicting.target(),
                        conflicting.initiatorRole(),
                        conflicting.object(),
                        conflicting.sourceNodeRid(),
                        conflicting.sourceNodeGeneration(),
                        conflicting.manifest(),
                        conflicting.applicationVersion(),
                        conflicting.deadlineUnixMs());
        assertNull(
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                4L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                ZLinkCanonicalRelocationProtocol.encodePrepare(differentIdentity))
                        .toCompletableFuture()
                        .join());
        var differentTarget =
                new ZLinkCanonicalRelocationProtocol.Prepare(
                        conflicting.id(),
                        conflicting.targetAttemptGeneration(),
                        conflicting.coordinator(),
                        new ZLinkCanonicalRelocationProtocol.Target(
                                prepare.target().nodeRid(),
                                prepare.target().nodeGeneration(),
                                prepare.target().ownerId() + "-different",
                                prepare.target().ownerLeaseGeneration()),
                        conflicting.initiatorRole(),
                        conflicting.object(),
                        conflicting.sourceNodeRid(),
                        conflicting.sourceNodeGeneration(),
                        conflicting.manifest(),
                        conflicting.applicationVersion(),
                        conflicting.deadlineUnixMs());
        assertNull(
                fixture.target
                        .apply(
                                fixture.sourceRid,
                                5L,
                                ServiceWireConstants.COMMAND_RELOCATION_PREPARE,
                                ZLinkCanonicalRelocationProtocol.encodePrepare(differentTarget))
                        .toCompletableFuture()
                        .join());
    }

    private static ZLinkCanonicalRelocationProtocol.Prepare prepare(
            ZLinkStandaloneActorRelocationFixture fixture,
            ZLinkSpotRetireControl.StageRequest request) {
        var participant = request.participants().getFirst();
        byte[] payload = request.relocationPayload();
        return new ZLinkCanonicalRelocationProtocol.Prepare(
                request.fence().aggregateId(),
                request.fence().aggregateGeneration(),
                new ZLinkCanonicalRelocationProtocol.Coordinator(
                        request.sourceOwnerId(),
                        request.sourceOwnerLeaseGeneration(),
                        request.sourceNodeRid(),
                        request.sourceNodeGeneration(),
                        fixture.sourceSnapshot.storeVersion()),
                new ZLinkCanonicalRelocationProtocol.Target(
                        request.targetNodeRid(),
                        request.targetNodeGeneration(),
                        request.targetOwnerId(),
                        request.targetOwnerLeaseGeneration()),
                ZLinkCanonicalRelocationProtocol.SOURCE,
                new ZLinkCanonicalRelocationProtocol.ObjectFence(
                        participant.objectKind(),
                        participant.objectId(),
                        "",
                        participant.objectGeneration(),
                        participant.sourceAuthorityOwnerGeneration()),
                request.sourceNodeRid(),
                request.sourceNodeGeneration(),
                ZLinkRelocationPayloadTransfer.manifest(payload, payload.length),
                ZLinkServiceRelocationEnvelopeCodec.decode(payload).applicationVersion(),
                STAGE_DEADLINE.toEpochMilli());
    }

    private static ZLinkSpotRetireControl.Target newRetireTarget(
            ZLinkSpotRetireControl.TargetEndpoint endpoint) throws Exception {
        var node =
                (ZLinkInternalMeshNode)
                        Proxy.newProxyInstance(
                                ZLinkInternalMeshNode.class.getClassLoader(),
                                new Class<?>[] {ZLinkInternalMeshNode.class},
                                (proxy, method, arguments) -> {
                                    if (method.getName().equals("setRelocationControlHandler")) {
                                        return null;
                                    }
                                    throw new UnsupportedOperationException(method.getName());
                                });
        return ZLinkSpotRetireControl.install(node, endpoint);
    }

    private static ZLinkCanonicalRelocationStateMachine.Fence targetFence(
            ZLinkCanonicalRelocationStateMachine machine) {
        return machine.targets.keySet().stream().findFirst().orElse(null);
    }

    private static final class FailingCleanupEndpoint extends CountingEndpoint {
        @Override
        public CompletionStage<Void> stage(ZLinkSpotRetireControl.StageRequest request) {
            return CompletableFuture.failedFuture(new IllegalStateException("pre-stage failure"));
        }

        @Override
        public CompletionStage<Void> abort(ZLinkSpotRetireControl.StageRequest request) {
            throw new IllegalStateException("target stage is unavailable");
        }
    }
}
