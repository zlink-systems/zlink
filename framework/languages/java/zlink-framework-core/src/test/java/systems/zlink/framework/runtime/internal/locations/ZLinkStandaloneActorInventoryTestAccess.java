package systems.zlink.framework.runtime.internal.locations;

import java.util.HexFormat;

public final class ZLinkStandaloneActorInventoryTestAccess {
    private ZLinkStandaloneActorInventoryTestAccess() {}

    public static String digest(String key, ZLinkAuthoritySnapshot snapshot) {
        return HexFormat.of()
                .formatHex(
                        ZLinkAggregateRelocationCoordinator.standaloneSourceDigest(
                                key, snapshot, snapshot.storeVersion()));
    }
}
