package systems.zlink.framework.runtime.internal.locations;

public sealed interface ZLinkAuthorityMutation
        permits ZLinkAuthorityPut,
                ZLinkAuthorityRestore,
                ZLinkAuthorityDelete,
                ZLinkAuthorityReincarnate,
                ZLinkAuthorityMutation.NewOwner {
    /** Publishes the target of the prepared, single-Actor authority CAS. */
    record NewOwner(byte[] payload, long expectedOwnerGeneration, ZLinkAuthorityRelocation prepared)
            implements ZLinkAuthorityMutation {
        public NewOwner {
            payload = java.util.Objects.requireNonNull(payload, "payload").clone();
            if (!prepared.phase().equals(ZLinkAuthorityRelocation.PREPARED)) {
                throw new IllegalArgumentException("NewOwner requires a prepared target");
            }
        }

        @Override
        public byte[] payload() {
            return payload.clone();
        }

        public boolean matches(long ownerGeneration, ZLinkAuthorityRelocation relocation) {
            return expectedOwnerGeneration == ownerGeneration && prepared.equals(relocation);
        }

        public ZLinkLocationOwnerToken owner() {
            var target = prepared.target();
            return new ZLinkLocationOwnerToken(
                    target.required("ownerId").textValue(),
                    ZLinkAuthorityRelocation.integer(target.required("ownerLeaseGeneration")));
        }

        public ZLinkPlacementAllocation allocation(ZLinkPlacementAllocation source) {
            var target = prepared.target();
            return new ZLinkPlacementAllocation(
                    source.state(),
                    source.objectKind(),
                    source.stableType(),
                    new ZLinkMeshNodeDescriptorKey(
                            source.descriptor().meshName(),
                            systems.zlink.contracts.core.RoutingId.fromHex(
                                    target.required("nodeRid").textValue())),
                    ZLinkAuthorityRelocation.integer(target.required("nodeGeneration")),
                    source.capacityBundle());
        }
    }

    static ZLinkAuthorityMutation reincarnate(byte[] payload) {
        return new ZLinkAuthorityReincarnate(payload);
    }

    static byte[] reincarnatePayload(ZLinkAuthorityMutation mutation) {
        return mutation instanceof ZLinkAuthorityReincarnate reincarnate
                ? reincarnate.payload()
                : null;
    }
}

record ZLinkAuthorityReincarnate(byte[] payload) implements ZLinkAuthorityMutation {
    ZLinkAuthorityReincarnate {
        payload = java.util.Objects.requireNonNull(payload, "payload").clone();
    }

    @Override
    public byte[] payload() {
        return payload.clone();
    }
}
