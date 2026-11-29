package systems.zlink.framework.runtime.spots;

import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.*;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.locationprovider.ZLinkLocationStore;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthoritySnapshot;
import systems.zlink.framework.runtime.internal.locations.ZLinkLocationOwnerToken;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;

import java.util.List;
import java.util.UUID;
import java.util.concurrent.CopyOnWriteArrayList;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

final class ZLinkSpotAggregateRelocationFixture {
    private static final String SPOT_ID = "actor-a";
    private static final String SOURCE_ENTRY = "source-entry";
    private static final RoutingId SOURCE_RID = RoutingId.from("source-node");

    final RoutingId targetRid = RoutingId.from("target-node");
    final UUID relocationId = UUID.randomUUID();
    final CountingEndpoint endpoint = new CountingEndpoint();
    final AtomicInteger prepareInvocations = new AtomicInteger();
    final AtomicReference<ZLinkCanonicalRelocationProtocol.Prepare> sentPrepare =
            new AtomicReference<>();
    final ZLinkLocationStore store;
    final ZLinkCanonicalRelocationStateMachine source;
    final ZLinkCanonicalRelocationStateMachine target;

    private final String authorityKey = ZLinkAuthorityKeyCodec.spot(SPOT_ID);
    private final ZLinkLocationOwnerToken sourceOwner;
    private final ZLinkLocationOwnerToken targetOwner;
    private final ZLinkAuthoritySnapshot sourceSnapshot;

    ZLinkSpotAggregateRelocationFixture() {
        var backing = relocationStore(StoreKind.IN_MEMORY);
        store = backing.store();
        var locations = backing.locations();
        sourceOwner = claimOwner(locations, "source-owner");
        targetOwner = claimOwner(locations, "target-owner");
        publish(locations, SOURCE_RID, 11, sourceOwner, SOURCE_ENTRY);
        publish(locations, targetRid, 12, targetOwner, backing.targetEntry());
        sourceSnapshot =
                commitSource(
                        locations,
                        ZLinkPlacementObjectKind.USER_SPOT,
                        authorityKey,
                        STABLE_TYPE,
                        SOURCE_RID,
                        sourceOwner,
                        authority(SPOT_ID, SOURCE_RID, 11, sourceOwner),
                        CAPACITY);
        var traced =
                observeAuthority(
                        locations,
                        (method, args) -> {
                            if (isPreparation(method, args)) {
                                prepareInvocations.incrementAndGet();
                            }
                        });
        var coordinator = new ZLinkAggregateRelocationCoordinator(traced);
        seal(
                coordinator,
                relocationId,
                authorityKey,
                sourceSnapshot,
                authority(SPOT_ID, targetRid, 12, targetOwner),
                OPEN);

        var sourcePeer = new AtomicReference<ZLinkCanonicalRelocationStateMachine>();
        var targetPeer = new AtomicReference<ZLinkCanonicalRelocationStateMachine>();
        var sourceNode =
                observePrepare(
                        node(SOURCE_RID, 11, targetPeer, new CopyOnWriteArrayList<>()),
                        sentPrepare::set);
        source =
                machine(
                        sourceNode,
                        SOURCE_ENTRY,
                        locations,
                        coordinator,
                        new CountingEndpoint(),
                        DELAY);
        sourcePeer.set(source);
        target =
                machine(
                        node(targetRid, 12, sourcePeer, new CopyOnWriteArrayList<>()),
                        backing.targetEntry(),
                        locations,
                        coordinator,
                        endpoint,
                        DELAY);
        targetPeer.set(target);
    }

    ZLinkSpotRetireControl.StageRequest request(byte[] applicationState) {
        return request(applicationState, 1);
    }

    ZLinkSpotRetireControl.StageRequest request(
            byte[] applicationState, long targetAttemptGeneration) {
        return new ZLinkSpotRetireControl.StageRequest(
                new ZLinkSpotRetireControl.Fence(relocationId, targetAttemptGeneration),
                SOURCE_RID,
                11,
                sourceOwner.ownerId(),
                sourceOwner.leaseGeneration(),
                targetRid,
                12,
                targetOwner.ownerId(),
                targetOwner.leaseGeneration(),
                "mesh",
                SPOT_ID,
                STABLE_TYPE,
                false,
                true,
                root(relocationId, SPOT_ID, sourceSnapshot, applicationState),
                List.of(
                        new ZLinkSpotRetireControl.ParticipantFence(
                                authorityKey,
                                ZLinkPlacementObjectKind.USER_SPOT.value(),
                                SPOT_ID,
                                STABLE_TYPE,
                                true,
                                sourceSnapshot.objectGeneration(),
                                sourceSnapshot.authorityOwnerGeneration())),
                List.of());
    }
}
