package systems.zlink.framework.runtime.internal.locations;

import java.util.Objects;

/**
 * Writes an opaque payload after matching the exact StoreVersion and owner token. The source lease
 * may have expired.
 */
public sealed interface ZLinkAuthorityRestore extends ZLinkAuthorityMutation
        permits ZLinkAuthorityRestore.Payload, ZLinkAuthorityRestore.Prepared {
    byte[] payload();

    ZLinkLocationOwnerToken expectedOwner();

    record Payload(byte[] payload, ZLinkLocationOwnerToken expectedOwner)
            implements ZLinkAuthorityRestore {
        public Payload {
            payload = Objects.requireNonNull(payload, "payload").clone();
            Objects.requireNonNull(expectedOwner, "expectedOwner");
        }

        @Override
        public byte[] payload() {
            return payload.clone();
        }
    }

    /** Advances the representative's relocation to Prepared in the same CAS. */
    record Prepared(
            byte[] payload,
            ZLinkLocationOwnerToken expectedOwner,
            ZLinkAuthorityRelocation relocation)
            implements ZLinkAuthorityRestore {
        public Prepared {
            payload = Objects.requireNonNull(payload, "payload").clone();
            Objects.requireNonNull(expectedOwner, "expectedOwner");
            if (!ZLinkAuthorityRelocation.PREPARED.equals(relocation.phase())) {
                throw new IllegalArgumentException("Restore requires a prepared target");
            }
        }

        @Override
        public byte[] payload() {
            return payload.clone();
        }
    }
}
