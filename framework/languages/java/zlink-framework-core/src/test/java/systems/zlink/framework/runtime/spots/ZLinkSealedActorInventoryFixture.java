package systems.zlink.framework.runtime.spots;

import systems.zlink.framework.locationprovider.ZLinkLocationStore;
import systems.zlink.framework.locationprovider.ZLinkStoreKey;
import systems.zlink.framework.locationprovider.ZLinkStoreScanRequest;
import systems.zlink.framework.locationprovider.ZLinkStoreWriteRequest;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateFence;
import systems.zlink.framework.runtime.internal.locations.ZLinkAggregateRelocationCoordinator;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthoritySnapshot;
import systems.zlink.framework.runtime.internal.locations.ZLinkStoreCancellation;

import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Proxy;
import java.util.List;
import java.util.UUID;

final class ZLinkSealedActorInventoryFixture {
    static final String INVENTORY_PREFIX = "zlink:v11:aggregate-inventory:";

    private ZLinkSealedActorInventoryFixture() {}

    static void seal(
            ZLinkAggregateRelocationCoordinator coordinator,
            UUID relocationId,
            String authorityKey,
            ZLinkAuthoritySnapshot snapshot,
            ZLinkStoreCancellation cancellation) {
        coordinator
                .prepareStandaloneSource(
                        new ZLinkAggregateRelocationCoordinator.ExpectedParticipant(
                                authorityKey,
                                snapshot.objectGeneration(),
                                snapshot.authorityOwnerGeneration(),
                                snapshot.storeVersion()),
                        ZLinkAggregateFence.markerlessRelocation(relocationId),
                        1,
                        cancellation)
                .toCompletableFuture()
                .join();
    }

    static byte[] actorRoot(
            UUID relocationId,
            String actorId,
            ZLinkAuthoritySnapshot source,
            byte[] state,
            byte[] joinRecovery,
            List<
                            systems.zlink.framework.runtime.protocol.ServiceWirePilotCodec
                                    .RelocationSessionBinding>
                    sessions) {
        return ZLinkCanonicalActorRelocationEnvelope.encode(
                relocationId,
                actorId,
                source.objectGeneration(),
                source.authorityOwnerGeneration(),
                1,
                true,
                state,
                List.of(),
                ZLinkSpotTimerRelocationEnvelope.encodeCanonical(List.of()),
                joinRecovery,
                sessions);
    }

    static ZLinkLocationStore traceInventory(ZLinkLocationStore store, List<String> operations) {
        return (ZLinkLocationStore)
                Proxy.newProxyInstance(
                        ZLinkLocationStore.class.getClassLoader(),
                        new Class<?>[] {ZLinkLocationStore.class},
                        (proxy, method, args) -> {
                            if (args != null
                                    && args[0] instanceof ZLinkStoreKey key
                                    && key.value().startsWith(INVENTORY_PREFIX)) {
                                operations.add("read " + key.value());
                            }
                            if (args != null
                                    && args[0] instanceof ZLinkStoreScanRequest scan
                                    && scan.prefix().startsWith(INVENTORY_PREFIX)) {
                                operations.add("scan " + scan.prefix());
                            }
                            if (args != null && args[0] instanceof ZLinkStoreWriteRequest write) {
                                write.mutations().stream()
                                        .filter(
                                                mutation ->
                                                        mutation.key()
                                                                .value()
                                                                .startsWith(INVENTORY_PREFIX))
                                        .forEach(
                                                mutation ->
                                                        operations.add(
                                                                mutation.getClass().getSimpleName()
                                                                        + " "
                                                                        + mutation.key().value()));
                            }
                            try {
                                return method.invoke(store, args);
                            } catch (InvocationTargetException failure) {
                                throw failure.getCause();
                            }
                        });
    }
}
