package systems.zlink.framework.runtime.spots;

import static org.junit.jupiter.api.Assertions.assertEquals;
import static org.junit.jupiter.api.Assertions.assertInstanceOf;
import static org.junit.jupiter.api.Assertions.assertTrue;

import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.CAPACITY;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.OPEN;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.STABLE_TYPE;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.authority;
import static systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.spotDescriptor;

import org.junit.jupiter.params.ParameterizedTest;
import org.junit.jupiter.params.provider.CsvSource;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.locations.ZLinkPlacementObjectKind;
import systems.zlink.framework.runtime.internal.locations.*;
import systems.zlink.framework.runtime.locations.ZLinkAuthorityKeyCodec;
import systems.zlink.framework.runtime.spots.ZLinkSealedSpotInventoryFixture.StoreKind;

import java.time.Duration;

final class ZLinkSpotCapacityLifecycleTest {
    @ParameterizedTest
    @CsvSource({"IN_MEMORY, 1, 2", "PROVIDER, 1, 2", "IN_MEMORY, 2, 1", "PROVIDER, 2, 1"})
    void previousLifecycleReservationOccupiesCapacityUntilReleased(
            StoreKind kind, int spotLimit, int typeLimit) {
        var locations = ZLinkSealedSpotInventoryFixture.relocationStore(kind).locations();
        var owner =
                assertInstanceOf(
                                ZLinkOwnerLeaseClaimed.class,
                                locations
                                        .claimOwnerLease("owner", Duration.ofMinutes(5))
                                        .toCompletableFuture()
                                        .join())
                        .token();
        var descriptor = new ZLinkMeshNodeDescriptorKey("mesh", RoutingId.from("capacity-node"));
        publish(locations, descriptor, owner, 11, spotLimit, typeLimit);
        var old =
                assertInstanceOf(
                                ZLinkObjectReserved.class,
                                locations
                                        .reserve(
                                                reservation("old-spot", descriptor, owner, 11),
                                                OPEN)
                                        .toCompletableFuture()
                                        .join())
                        .reservation();

        assertEquals(
                ZLinkLocationWriteStatus.STORED,
                locations.removeMeshNode(descriptor, owner).toCompletableFuture().join());
        publish(locations, descriptor, owner, 12, spotLimit, typeLimit);
        var next = reservation("new-spot", descriptor, owner, 12);
        assertInstanceOf(
                ZLinkPlacementCapacityExhausted.class,
                locations.reserve(next, OPEN).toCompletableFuture().join());

        assertTrue(
                locations
                        .releaseEndedReservation(old.authorityKey(), old.storeVersion(), OPEN)
                        .toCompletableFuture()
                        .join());
        assertInstanceOf(
                ZLinkObjectReserved.class,
                locations.reserve(next, OPEN).toCompletableFuture().join());
    }

    private static void publish(
            ZLinkLocationRepository locations,
            ZLinkMeshNodeDescriptorKey descriptor,
            ZLinkLocationOwnerToken owner,
            long generation,
            int spotLimit,
            int typeLimit) {
        assertEquals(
                ZLinkLocationWriteStatus.STORED,
                locations
                        .updateMeshNode(
                                spotDescriptor(
                                        descriptor.rid(), generation, owner, spotLimit, typeLimit),
                                ZLinkLocationWriteIntent.NEW_CLAIM)
                        .toCompletableFuture()
                        .join()
                        .status());
    }

    private static ZLinkObjectReservationRequest reservation(
            String id,
            ZLinkMeshNodeDescriptorKey descriptor,
            ZLinkLocationOwnerToken owner,
            long generation) {
        return new ZLinkObjectReservationRequest(
                ZLinkPlacementObjectKind.USER_SPOT,
                ZLinkAuthorityKeyCodec.spot(id),
                STABLE_TYPE,
                "creation-root",
                new byte[32],
                32,
                descriptor,
                generation,
                owner,
                authority(id, descriptor.rid(), generation, owner),
                CAPACITY);
    }
}
