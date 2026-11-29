package systems.zlink.framework.runtime.internal.locations;

import com.fasterxml.jackson.databind.JsonNode;
import com.fasterxml.jackson.databind.node.JsonNodeFactory;
import com.fasterxml.jackson.databind.node.ObjectNode;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.runtime.internal.backend.ZLinkRequestFailureMapping;
import systems.zlink.framework.runtime.internal.service.ZLinkServiceRelocationEnvelopeCodec;
import systems.zlink.framework.runtime.protocol.ServiceWireConstants;

import java.util.List;
import java.util.Map;
import java.util.UUID;

/** Immutable Location runtime §3.4 relocation value; extensions survive authority CAS. */
public final class ZLinkAuthorityRelocation {
    static final String CAPTURED = "captured";
    static final String PREPARED = "prepared";
    private static final List<String> PHASES =
            List.of(
                    "preparing",
                    CAPTURED,
                    PREPARED,
                    "committed",
                    "activating",
                    "activated",
                    "cleaning",
                    "completed",
                    "aborted");
    private final ObjectNode value;

    public ZLinkAuthorityRelocation(JsonNode value) {
        object(value);
        uuid(value.get("relocationId"));
        String phase = text(value.get("phase"));
        if (!PHASES.contains(phase)) throw invalid();
        fence(value.get("source"));
        JsonNode target = value.get("target");
        if (target == null) throw invalid();
        boolean beforeTarget = phase.equals("preparing") || phase.equals(CAPTURED);
        if (target.isNull()) {
            if (!beforeTarget && !phase.equals("aborted")) throw invalid();
        } else {
            if (beforeTarget) throw invalid();
            fence(target);
            integer(target.get("attemptGeneration"));
        }
        fence(value.get("coordinator"));
        text(value.get("coordinator").get("expectedStoreVersion"));
        sha(value.get("sourceInventorySha256"));
        integer(value.get("applicationVersion"));
        if (value.has("completion")) readCompletion(value.get("completion"));
        this.value = ((ObjectNode) value).deepCopy();
    }

    record Completion(
            long acceptedRequests,
            long completedResults,
            long pendingDeliveries,
            String reference,
            String sha256) {}

    Completion completion() {
        JsonNode completion = value.get("completion");
        return completion == null ? null : readCompletion(completion);
    }

    boolean publishesCompletionAfter(ZLinkAuthorityRelocation previous) {
        JsonNode reference = value.path("completion").path("reference");
        return reference.isTextual()
                && (previous == null
                        || !reference.equals(previous.value.path("completion").path("reference")));
    }

    ZLinkAuthorityRelocation withCompletion(Completion completion) {
        ObjectNode next = json();
        ObjectNode node = next.withObjectProperty("completion");
        node.put("acceptedRequests", Long.toUnsignedString(completion.acceptedRequests()));
        node.put("completedResults", Long.toUnsignedString(completion.completedResults()));
        node.put("pendingDeliveries", Long.toUnsignedString(completion.pendingDeliveries()));
        node.put("reference", completion.reference());
        node.put("sha256", completion.sha256());
        return new ZLinkAuthorityRelocation(next);
    }

    private static Completion readCompletion(JsonNode completion) {
        object(completion);
        long accepted = integer(completion.get("acceptedRequests"));
        long completed = integer(completion.get("completedResults"));
        long pending = integer(completion.get("pendingDeliveries"));
        if (Long.compareUnsigned(completed, accepted) > 0
                || Long.compareUnsigned(pending, completed) > 0) throw invalid();
        JsonNode reference = completion.get("reference");
        JsonNode checksum = completion.get("sha256");
        if (reference == null || checksum == null || reference.isNull() != checksum.isNull())
            throw invalid();
        if (reference.isNull()) return new Completion(accepted, completed, pending, null, null);
        sha(checksum);
        return new Completion(accepted, completed, pending, text(reference), checksum.textValue());
    }

    public ObjectNode json() {
        return value.deepCopy();
    }

    public UUID relocationId() {
        return UUID.fromString(value.get("relocationId").textValue());
    }

    public int phaseOrdinal() {
        return PHASES.indexOf(phase()) + 1;
    }

    /**
     * Ordered progress check. {@code aborted} is an unordered terminal: an aborted relocation has
     * reached only {@code aborted}, and no ordered phase reaches {@code aborted}.
     */
    public boolean hasReached(String phase) {
        if (!PHASES.contains(phase)) throw new IllegalArgumentException("Unknown relocation phase");
        if (aborted() || phase.equals("aborted")) return aborted() && phase.equals("aborted");
        return phaseOrdinal() >= PHASES.indexOf(phase) + 1;
    }

    public boolean aborted() {
        return phase().equals("aborted");
    }

    public String phase() {
        return value.get("phase").textValue();
    }

    public JsonNode source() {
        return value.get("source").deepCopy();
    }

    public JsonNode target() {
        return value.get("target").deepCopy();
    }

    public JsonNode coordinator() {
        return value.get("coordinator").deepCopy();
    }

    String sourceInventorySha256() {
        return value.get("sourceInventorySha256").textValue();
    }

    public long applicationVersion() {
        return integer(value.get("applicationVersion"));
    }

    public ZLinkAuthorityRelocation phase(String phase) {
        ObjectNode next = json();
        next.put("phase", phase);
        return new ZLinkAuthorityRelocation(next);
    }

    public String coordinatorExpectedStoreVersion() {
        return value.get("coordinator").get("expectedStoreVersion").textValue();
    }

    public static ZLinkCanonicalRelocationAuthorityStateCodec.Published publication(
            ZLinkAuthoritySnapshot snapshot, long requestAggregateGeneration) {
        ZLinkAuthorityRelocation relocation = snapshot.relocation();
        if (relocation == null)
            return ZLinkCanonicalRelocationAuthorityStateCodec.decode(snapshot.payload());
        var source = relocation.source();
        var target = relocation.target();
        var coordinator = relocation.coordinator();
        long generation =
                snapshot.aggregateGeneration() == 0
                        ? requestAggregateGeneration
                        : snapshot.aggregateGeneration();
        return new ZLinkCanonicalRelocationAuthorityStateCodec.Published(
                relocation.relocationId(),
                generation,
                target.isNull()
                        ? 0
                        : ZLinkAuthorityRelocation.integer(target.get("attemptGeneration")),
                null,
                0,
                source.get("ownerId").asText(),
                ZLinkAuthorityRelocation.integer(source.get("ownerLeaseGeneration")),
                RoutingId.fromHex(source.get("nodeRid").asText()),
                ZLinkAuthorityRelocation.integer(source.get("nodeGeneration")),
                target.isNull()
                        ? RoutingId.from(new byte[0])
                        : RoutingId.fromHex(target.get("nodeRid").asText()),
                target.isNull()
                        ? 0
                        : ZLinkAuthorityRelocation.integer(target.get("nodeGeneration")),
                target.isNull() ? "" : target.get("ownerId").asText(),
                target.isNull()
                        ? 0
                        : ZLinkAuthorityRelocation.integer(target.get("ownerLeaseGeneration")),
                coordinator.get("ownerId").asText(),
                ZLinkAuthorityRelocation.integer(coordinator.get("ownerLeaseGeneration")),
                RoutingId.fromHex(coordinator.get("nodeRid").asText()),
                ZLinkAuthorityRelocation.integer(coordinator.get("nodeGeneration")),
                relocation.coordinatorExpectedStoreVersion(),
                relocation.phaseOrdinal(),
                relocation.applicationVersion(),
                0,
                snapshot.payload());
    }

    static ZLinkAuthorityRelocation preparing(
            ZLinkAuthoritySnapshot snapshot,
            ZLinkAuthoritySnapshot primary,
            UUID id,
            String digest,
            long applicationVersion) {
        ObjectNode value = JsonNodeFactory.instance.objectNode();
        value.put("relocationId", id.toString());
        value.put("phase", "preparing");
        value.set("source", fence(snapshot));
        value.putNull("target");
        ObjectNode coordinator = fence(primary);
        coordinator.put("expectedStoreVersion", primary.storeVersion());
        value.set("coordinator", coordinator);
        value.put("sourceInventorySha256", digest);
        value.put("applicationVersion", Long.toUnsignedString(applicationVersion));
        return new ZLinkAuthorityRelocation(value);
    }

    static ZLinkAuthorityRelocation prepared(
            ZLinkAuthoritySnapshot snapshot,
            ZLinkAggregateRelocationCoordinator.Request request,
            byte[] digest) {
        var existing = snapshot.relocation();
        var root = ZLinkServiceRelocationEnvelopeCodec.decode(request.root());
        if (root.relocationHigh() != request.aggregateId().getMostSignificantBits()
                || root.relocationLow() != request.aggregateId().getLeastSignificantBits())
            throw new IllegalArgumentException("Relocation root identity differs");
        var legacy =
                existing == null
                        ? ZLinkCanonicalRelocationAuthorityStateCodec.decode(snapshot.payload())
                        : null;
        if (legacy != null
                && (!legacy.aggregateId().equals(request.aggregateId())
                        || (legacy.phase() != 2
                                && (!legacy.targetNodeRid().equals(request.targetDescriptor().rid())
                                        || legacy.targetNodeGeneration()
                                                != request.targetDescriptorLifecycleGeneration()
                                        || !legacy.targetOwnerId()
                                                .equals(request.targetOwner().ownerId())
                                        || legacy.targetOwnerLeaseGeneration()
                                                != request.targetOwner().leaseGeneration()))))
            throw new IllegalArgumentException("Legacy relocation successor fence differs");
        var value =
                existing == null
                        ? com.fasterxml.jackson.databind.node.JsonNodeFactory.instance.objectNode()
                        : existing.json();
        if (existing != null && !existing.relocationId().equals(request.aggregateId()))
            throw new IllegalArgumentException("Relocation identity differs");
        value.put("relocationId", request.aggregateId().toString());
        value.put("phase", PREPARED);
        if (existing == null) {
            var source = fence(snapshot);
            var coordinator = fence(snapshot);
            if (legacy != null) {
                source.put("nodeRid", legacy.sourceNodeRid().toHex());
                source.put("nodeGeneration", Long.toUnsignedString(legacy.sourceNodeGeneration()));
                source.put("ownerId", legacy.sourceOwnerId());
                source.put(
                        "ownerLeaseGeneration",
                        Long.toUnsignedString(legacy.sourceOwnerLeaseGeneration()));
                coordinator.put("nodeRid", legacy.coordinatorNodeRid().toHex());
                coordinator.put(
                        "nodeGeneration",
                        Long.toUnsignedString(legacy.coordinatorNodeGeneration()));
                coordinator.put("ownerId", legacy.coordinatorOwnerId());
                coordinator.put(
                        "ownerLeaseGeneration",
                        Long.toUnsignedString(legacy.coordinatorLeaseGeneration()));
            }
            value.set("source", source);
            coordinator.put(
                    "expectedStoreVersion",
                    legacy == null
                            ? request.coordinatorExpectedStoreVersion()
                            : legacy.coordinatorExpectedStoreVersion());
            value.set("coordinator", coordinator);
            value.put("sourceInventorySha256", java.util.HexFormat.of().formatHex(digest));
            value.put("applicationVersion", Long.toUnsignedString(root.applicationVersion()));
        }
        var target =
                targetFence(
                        request.targetDescriptor(), request.targetDescriptorLifecycleGeneration(),
                        request.targetOwner(), request.targetAttemptGeneration());
        if (existing != null && !existing.target().isNull() && !existing.target().equals(target))
            throw new IllegalArgumentException("Relocation successor target fence differs");
        value.set("target", target);
        return new ZLinkAuthorityRelocation(value);
    }

    boolean canRestoreStandaloneSource() {
        return phase().equals(CAPTURED) || phase().equals(PREPARED);
    }

    public ZLinkAuthorityRelocation prepareStandaloneActor(
            ZLinkMeshNodeDescriptorKey descriptor,
            long lifecycleGeneration,
            ZLinkLocationOwnerToken owner,
            long attempt) {
        var next = targetFence(descriptor, lifecycleGeneration, owner, attempt);
        var current = target();
        if (phase().equals(CAPTURED) && attempt == 1) {
            return replaceTarget(next);
        }
        if (phase().equals(PREPARED) && current instanceof ObjectNode previous) {
            long prior = integer(previous.remove("attemptGeneration"));
            var process = next.deepCopy();
            process.remove("attemptGeneration");
            if (process.properties().stream()
                    .allMatch(field -> field.getValue().equals(previous.get(field.getKey())))) {
                if (attempt == prior) return this;
                if (prior != Long.MAX_VALUE && attempt == prior + 1) {
                    previous.put("attemptGeneration", Long.toUnsignedString(attempt));
                    return replaceTarget(previous);
                }
            }
        }
        throw ZLinkRequestFailureMapping.receivedFailure(
                ZLinkFrameworkErrorKind.UNAVAILABLE,
                "Standalone Actor relocation target attempt differs",
                (int) ServiceWireConstants.FRAMEWORK_ERROR_ACTOR_LOCATION_STALE,
                Map.of());
    }

    private ZLinkAuthorityRelocation replaceTarget(ObjectNode target) {
        var next = json();
        next.put("phase", PREPARED);
        next.set("target", target);
        return new ZLinkAuthorityRelocation(next);
    }

    private static ObjectNode targetFence(
            ZLinkMeshNodeDescriptorKey descriptor,
            long lifecycleGeneration,
            ZLinkLocationOwnerToken owner,
            long attempt) {
        var target = JsonNodeFactory.instance.objectNode();
        target.put("nodeRid", descriptor.rid().toHex());
        target.put("nodeGeneration", Long.toUnsignedString(lifecycleGeneration));
        target.put("ownerId", owner.ownerId());
        target.put("ownerLeaseGeneration", Long.toUnsignedString(owner.leaseGeneration()));
        target.put("attemptGeneration", Long.toUnsignedString(attempt));
        return target;
    }

    static ObjectNode fence(ZLinkAuthoritySnapshot snapshot) {
        ObjectNode result = JsonNodeFactory.instance.objectNode();
        result.put("nodeRid", snapshot.allocation().descriptor().rid().toHex());
        result.put(
                "nodeGeneration",
                Long.toUnsignedString(snapshot.allocation().descriptorLifecycleGeneration()));
        result.put("ownerId", snapshot.ownerId());
        result.put("ownerLeaseGeneration", Long.toUnsignedString(snapshot.ownerLeaseGeneration()));
        return result;
    }

    static void object(JsonNode value) {
        if (value == null || !value.isObject()) throw invalid();
    }

    static String text(JsonNode value) {
        if (value == null || !value.isTextual() || value.textValue().isEmpty()) throw invalid();
        return value.textValue();
    }

    static long integer(JsonNode value) {
        String text = text(value);
        if (!text.matches("0|[1-9][0-9]*")) throw invalid();
        try {
            return Long.parseUnsignedLong(text);
        } catch (NumberFormatException invalid) {
            throw invalid();
        }
    }

    static void uuid(JsonNode value) {
        if (!text(value).matches("[0-9a-f]{8}-(?:[0-9a-f]{4}-){3}[0-9a-f]{12}")) throw invalid();
    }

    static void sha(JsonNode value) {
        if (!text(value).matches("[0-9a-f]{64}")) throw invalid();
    }

    private static void fence(JsonNode value) {
        object(value);
        if (!text(value.get("nodeRid")).matches("(?:[0-9a-f]{2})+")) throw invalid();
        integer(value.get("nodeGeneration"));
        text(value.get("ownerId"));
        integer(value.get("ownerLeaseGeneration"));
    }

    private static IllegalArgumentException invalid() {
        return new IllegalArgumentException("Invalid authority aggregate relocation");
    }

    @Override
    public boolean equals(Object other) {
        return other instanceof ZLinkAuthorityRelocation relocation
                && value.equals(relocation.value);
    }

    @Override
    public int hashCode() {
        return value.hashCode();
    }
}
