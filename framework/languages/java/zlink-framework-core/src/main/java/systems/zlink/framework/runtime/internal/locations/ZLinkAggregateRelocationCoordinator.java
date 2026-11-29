package systems.zlink.framework.runtime.internal.locations;

import systems.zlink.contracts.core.RoutingId;
import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.errors.ZLinkFrameworkException;
import systems.zlink.framework.locations.*;
import systems.zlink.framework.runtime.locations.ZLinkActorAuthorityPayloadCodec;

import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Comparator;
import java.util.HashSet;
import java.util.HexFormat;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionException;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.function.Function;
import java.util.function.Predicate;
import java.util.function.Supplier;
import java.util.stream.Collectors;
import java.util.zip.CRC32C;

/**
 * Coordinates Location Store authority for direct-transfer relocation. A standalone Actor commits
 * its own authority. An aggregate commits all participant routes in one bounded write. The handoff
 * payload travels from source memory on the wire (spec 28 §4.2).
 */
public final class ZLinkAggregateRelocationCoordinator {
    private static final byte[] EMPTY_MEMBERSHIP = "[]".getBytes(StandardCharsets.UTF_8);
    private static final ZLinkStoreCancellation NEVER_CANCELLED = () -> false;

    private static final ZLinkActorAuthorityPayloadCodec ACTOR_PAYLOAD_CODEC =
            new ZLinkActorAuthorityPayloadCodec();

    final ZLinkLocationRepository authorityStore;
    private final Predicate<ZLinkLocationOwnerToken> ownerLeaseValid;

    public ZLinkAggregateRelocationCoordinator(ZLinkLocationRepository authorityStore) {
        this(authorityStore, ignored -> false);
    }

    public ZLinkAggregateRelocationCoordinator(
            ZLinkLocationRepository authorityStore,
            Predicate<ZLinkLocationOwnerToken> ownerLeaseValid) {
        this.authorityStore = Objects.requireNonNull(authorityStore, "authorityStore");
        this.ownerLeaseValid = Objects.requireNonNull(ownerLeaseValid, "ownerLeaseValid");
    }

    public CompletionStage<AggregatePrepared> prepare(
            Request request, ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(request, "request");
        Objects.requireNonNull(cancellation, "cancellation");
        return prepareAuthority(request, cancellation);
    }

    public CompletionStage<Published> commit(
            Prepared prepared, ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(prepared, "prepared");
        Objects.requireNonNull(cancellation, "cancellation");
        return switch (prepared) {
            case AggregatePrepared aggregate -> commitAuthority(aggregate, cancellation);
            case StandalonePrepared standalone -> commitStandalone(standalone, cancellation);
        };
    }

    public record ExpectedParticipant(
            String authorityKey,
            long objectGeneration,
            long sourceAuthorityOwnerGeneration,
            String storeVersion) {
        public ExpectedParticipant(
                String authorityKey, long objectGeneration, long sourceAuthorityOwnerGeneration) {
            this(authorityKey, objectGeneration, sourceAuthorityOwnerGeneration, null);
        }

        public ExpectedParticipant {
            if (authorityKey == null
                    || authorityKey.isBlank()
                    || objectGeneration <= 0
                    || sourceAuthorityOwnerGeneration <= 0) {
                throw new IllegalArgumentException("published participant fence is invalid");
            }
        }
    }

    /**
     * Replaces target-published relocation slots with steady authority payloads. Ownership and both
     * object generations are preserved by StoreVersion CAS.
     */
    public CompletionStage<Void> normalizePublishedAggregate(
            List<ExpectedParticipant> participants,
            ZLinkAggregateFence activatedFence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkStoreCancellation cancellation) {
        List<ExpectedParticipant> expected =
                List.copyOf(Objects.requireNonNull(participants, "participants"));
        Objects.requireNonNull(activatedFence, "activatedFence");
        Objects.requireNonNull(targetOwner, "targetOwner");
        Objects.requireNonNull(cancellation, "cancellation");
        if (expected.isEmpty()) {
            throw new IllegalArgumentException("completed aggregate participant fence is invalid");
        }
        return finishPublishedPhases(expected, activatedFence, cancellation)
                .thenCompose(
                        ignoredPhase -> {
                            List<Participant> steady = new ArrayList<>();
                            var alreadySteady = new AtomicInteger();
                            CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
                            for (ExpectedParticipant participant : expected) {
                                reads =
                                        reads.thenCompose(
                                                ignored ->
                                                        authorityStore
                                                                .read(
                                                                        participant.authorityKey(),
                                                                        cancellation)
                                                                .thenCompose(
                                                                        read ->
                                                                                collectSteadyParticipant(
                                                                                        participant,
                                                                                        activatedFence,
                                                                                        targetOwner,
                                                                                        read,
                                                                                        steady,
                                                                                        alreadySteady)));
                            }
                            CompletionStage<Void> participantReads = reads;
                            return authorityStore
                                    .readAggregateProgress(activatedFence, cancellation)
                                    .thenCompose(
                                            marker -> {
                                                return participantReads.thenCompose(
                                                        ignored -> {
                                                            if (alreadySteady.get() + steady.size()
                                                                    != expected.size()) {
                                                                return failed(
                                                                        new RelocationDataLostException(
                                                                                "published relocation normalization has"
                                                                                        + " an unknown participant state"));
                                                            }
                                                            CompletionStage<Void> writes =
                                                                    CompletableFuture
                                                                            .completedFuture(null);
                                                            for (Participant participant : steady) {
                                                                writes =
                                                                        writes.thenCompose(
                                                                                unused ->
                                                                                        normalizeParticipant(
                                                                                                participant,
                                                                                                targetOwner,
                                                                                                cancellation));
                                                            }
                                                            return writes.thenCompose(
                                                                    ignoredWrite ->
                                                                            removeProgressAfterNormalization(
                                                                                    activatedFence,
                                                                                    marker,
                                                                                    cancellation));
                                                        });
                                            });
                        });
    }

    private CompletionStage<Void> finishPublishedPhases(
            List<ExpectedParticipant> participants,
            ZLinkAggregateFence fence,
            ZLinkStoreCancellation cancellation) {
        return advancePublished(participants, fence, "activated", cancellation)
                .thenCompose(
                        ignored -> advancePublished(participants, fence, "cleaning", cancellation))
                .thenCompose(
                        ignored ->
                                advancePublished(participants, fence, "completed", cancellation));
    }

    private CompletionStage<Void> normalizeParticipant(
            Participant participant,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkStoreCancellation cancellation) {
        return authorityStore
                .compareExchange(
                        participant.authorityKey(),
                        new ZLinkAuthorityExpectFound(participant.expectedStoreVersion()),
                        ZLinkAuthorityPut.relocation(
                                participant.applicationAuthorityPayload(), null),
                        cancellation)
                .thenCompose(
                        result -> {
                            if (result instanceof ZLinkAuthorityStored) {
                                return CompletableFuture.completedFuture(null);
                            }
                            return authorityStore
                                    .read(participant.authorityKey(), cancellation)
                                    .thenCompose(
                                            read ->
                                                    read instanceof ZLinkAuthoritySnapshot snapshot
                                                                    && isSteadySnapshot(
                                                                            snapshot,
                                                                            participant,
                                                                            targetOwner)
                                                            ? CompletableFuture.completedFuture(
                                                                    null)
                                                            : failed(
                                                                    new RelocationDataLostException(
                                                                            "steady authority"
                                                                                    + " normalization"
                                                                                    + " CAS conflicted:"
                                                                                    + " "
                                                                                    + participant
                                                                                            .authorityKey())));
                        });
    }

    private static boolean isSteadySnapshot(
            ZLinkAuthoritySnapshot snapshot,
            Participant participant,
            ZLinkLocationOwnerToken targetOwner) {
        return snapshot.objectGeneration() == participant.objectGeneration()
                && snapshot.authorityOwnerGeneration() == participant.authorityOwnerGeneration()
                && snapshot.ownerId().equals(targetOwner.ownerId())
                && snapshot.ownerLeaseGeneration() == targetOwner.leaseGeneration()
                && snapshot.relocation() == null
                && ZLinkCanonicalRelocationAuthorityStateCodec.decode(snapshot.payload()) == null;
    }

    private CompletionStage<Void> removeProgressAfterNormalization(
            ZLinkAggregateFence fence,
            Optional<ZLinkAggregateProgressSnapshot> marker,
            ZLinkStoreCancellation cancellation) {
        if (marker.isEmpty()) {
            return CompletableFuture.completedFuture(null);
        }
        return authorityStore
                .removeAggregateProgress(fence, marker.get().storeVersion(), cancellation)
                .thenCompose(
                        removed -> {
                            if (removed) {
                                return CompletableFuture.completedFuture(null);
                            }
                            return authorityStore
                                    .readAggregateProgress(fence, cancellation)
                                    .thenCompose(
                                            current -> {
                                                if (current.isEmpty()) {
                                                    return CompletableFuture.completedFuture(null);
                                                }
                                                return authorityStore
                                                        .removeAggregateProgress(
                                                                fence,
                                                                current.get().storeVersion(),
                                                                cancellation)
                                                        .thenCompose(
                                                                retried ->
                                                                        retried
                                                                                ? CompletableFuture
                                                                                        .completedFuture(
                                                                                                null)
                                                                                : failed(
                                                                                        new RelocationDataLostException(
                                                                                                "aggregate"
                                                                                                        + " progress"
                                                                                                        + " removal"
                                                                                                        + " lost"
                                                                                                        + " its StoreVersion"
                                                                                                        + " race")));
                                            });
                        });
    }

    private CompletionStage<Void> collectSteadyParticipant(
            ExpectedParticipant participant,
            ZLinkAggregateFence activatedFence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkAuthorityReadResult read,
            List<Participant> steady,
            AtomicInteger alreadySteady) {
        if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                || !matchesSteadyOwner(snapshot, participant, targetOwner)) {
            return failed(
                    new RelocationDataLostException(
                            "completed relocation participant has a different owner fence: "
                                    + participant.authorityKey()));
        }
        var publication =
                ZLinkAuthorityRelocation.publication(
                        snapshot, activatedFence.aggregateGeneration());
        if (publication == null) {
            alreadySteady.incrementAndGet();
            return CompletableFuture.completedFuture(null);
        }
        if (!matchesCompletedParticipant(
                snapshot, publication, participant, activatedFence, targetOwner)) {
            return failed(
                    new RelocationDataLostException(
                            "completed relocation participant has a different normalization fence: "
                                    + participant.authorityKey()));
        }
        steady.add(
                new Participant(
                        participant.authorityKey(),
                        snapshot.allocation().objectKind(),
                        snapshot.objectGeneration(),
                        snapshot.authorityOwnerGeneration(),
                        snapshot.storeVersion(),
                        ZLinkAuthorityGenerationTransition.PRESERVE,
                        publication.applicationPayload(),
                        new byte[0]));
        return CompletableFuture.completedFuture(null);
    }

    private static boolean matchesCompletedParticipant(
            ZLinkAuthoritySnapshot snapshot,
            ZLinkCanonicalRelocationAuthorityStateCodec.Published publication,
            ExpectedParticipant participant,
            ZLinkAggregateFence activatedFence,
            ZLinkLocationOwnerToken targetOwner) {
        return publication != null
                && snapshot.objectGeneration() == participant.objectGeneration()
                && ownerGenerationAdvanced(
                        participant.sourceAuthorityOwnerGeneration(),
                        snapshot.authorityOwnerGeneration())
                && snapshot.ownerId().equals(targetOwner.ownerId())
                && snapshot.ownerLeaseGeneration() == targetOwner.leaseGeneration()
                && publication.aggregateId().equals(activatedFence.aggregateId())
                && publication.aggregateGeneration() == activatedFence.aggregateGeneration()
                && publication.targetOwnerId().equals(targetOwner.ownerId())
                && publication.targetOwnerLeaseGeneration() == targetOwner.leaseGeneration()
                && publication.targetNodeRid().equals(snapshot.allocation().descriptor().rid())
                && publication.targetNodeGeneration()
                        == snapshot.allocation().descriptorLifecycleGeneration();
    }

    private static boolean matchesSteadyOwner(
            ZLinkAuthoritySnapshot snapshot,
            ExpectedParticipant participant,
            ZLinkLocationOwnerToken targetOwner) {
        return snapshot.objectGeneration() == participant.objectGeneration()
                && ownerGenerationAdvanced(
                        participant.sourceAuthorityOwnerGeneration(),
                        snapshot.authorityOwnerGeneration())
                && snapshot.ownerId().equals(targetOwner.ownerId())
                && snapshot.ownerLeaseGeneration() == targetOwner.leaseGeneration();
    }

    public CompletionStage<Void> abort(AggregatePrepared prepared) {
        Objects.requireNonNull(prepared, "prepared");
        return authorityStore
                .abortAggregate(prepared.fence(), NEVER_CANCELLED)
                .thenCompose(
                        result -> {
                            if (result != ZLinkAggregateAbortResult.ABORTED
                                    && result != ZLinkAggregateAbortResult.ALREADY_ABORTED) {
                                return failed(
                                        new IllegalStateException(
                                                "aggregate relocation abort was rejected: "
                                                        + result));
                            }
                            return CompletableFuture.<Void>completedFuture(null);
                        });
    }

    /**
     * Aborts a target-prepared aggregate before cutover without deleting the independently owned
     * immutable source root.
     */
    public CompletionStage<Void> abortPreparedFence(
            ZLinkAggregateFence fence, ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(fence, "fence");
        Objects.requireNonNull(cancellation, "cancellation");
        return authorityStore
                .abortAggregate(fence, cancellation)
                .thenCompose(
                        result ->
                                result == ZLinkAggregateAbortResult.ABORTED
                                                || result
                                                        == ZLinkAggregateAbortResult.ALREADY_ABORTED
                                        ? CompletableFuture.completedFuture(null)
                                        : failed(new AuthorityConflictException(result)));
    }

    public CompletionStage<ZLinkAuthoritySnapshot> prepareStandaloneSource(
            ExpectedParticipant participant,
            ZLinkAggregateFence fence,
            long applicationVersion,
            ZLinkStoreCancellation cancellation) {
        return sourcePhase(
                List.of(participant),
                participant.authorityKey(),
                fence,
                applicationVersion,
                entries -> {
                    var source = entries.getFirst().snapshot();
                    var previous = source.relocation();
                    String version =
                            previous == null
                                    ? source.storeVersion()
                                    : previous.coordinatorExpectedStoreVersion();
                    return CompletableFuture.completedFuture(
                            HexFormat.of()
                                    .formatHex(
                                            standaloneSourceDigest(
                                                    participant.authorityKey(), source, version)));
                },
                ZLinkAuthoritySnapshot::payload,
                "preparing",
                cancellation);
    }

    static byte[] standaloneSourceDigest(
            String key, ZLinkAuthoritySnapshot snapshot, String originalVersion) {
        return ZLinkAggregateInventoryStore.digest(
                List.of(
                        new ZLinkAggregateParticipant(
                                key,
                                snapshot.objectGeneration(),
                                snapshot.authorityOwnerGeneration(),
                                originalVersion,
                                ZLinkAuthorityGenerationTransition.NEW_OWNER,
                                snapshot.payload(),
                                EMPTY_MEMBERSHIP)));
    }

    /** Seals inventory before publishing the source preparing phase. */
    public CompletionStage<ZLinkAuthoritySnapshot> prepareSource(
            List<ExpectedParticipant> participants,
            String primaryKey,
            ZLinkAggregateFence fence,
            long applicationVersion,
            Function<ZLinkAuthoritySnapshot, byte[]> authorityPayload,
            ZLinkStoreCancellation cancellation) {
        return sourcePhase(
                participants,
                primaryKey,
                fence,
                applicationVersion,
                snapshots ->
                        authorityStore
                                .sealAggregateInventory(
                                        fence,
                                        snapshots.stream()
                                                .sorted(
                                                        Comparator.comparing(
                                                                ZLinkAuthorityEntry::key,
                                                                ZLinkAggregateInventoryStore
                                                                        ::compareKeys))
                                                .map(
                                                        entry -> {
                                                            var snapshot = entry.snapshot();
                                                            return new ZLinkAggregateParticipant(
                                                                    entry.key(),
                                                                    snapshot.objectGeneration(),
                                                                    snapshot
                                                                            .authorityOwnerGeneration(),
                                                                    snapshot.storeVersion(),
                                                                    ZLinkAuthorityGenerationTransition
                                                                            .NEW_OWNER,
                                                                    authorityPayload.apply(
                                                                            snapshot),
                                                                    EMPTY_MEMBERSHIP);
                                                        })
                                                .toList(),
                                        cancellation)
                                .thenApply(HexFormat.of()::formatHex),
                snapshot ->
                        ZLinkCanonicalRelocationAuthorityStateCodec.applicationPayloadOrOriginal(
                                snapshot.payload()),
                "preparing",
                cancellation);
    }

    public CompletionStage<ZLinkAuthoritySnapshot> captureSource(
            List<ExpectedParticipant> participants,
            String primaryKey,
            ZLinkAggregateFence fence,
            long applicationVersion,
            ZLinkStoreCancellation cancellation) {
        return sourcePhase(
                participants,
                primaryKey,
                fence,
                applicationVersion,
                snapshots -> capturedDigest(snapshots, primaryKey, fence),
                snapshot ->
                        ZLinkCanonicalRelocationAuthorityStateCodec.applicationPayloadOrOriginal(
                                snapshot.payload()),
                ZLinkAuthorityRelocation.CAPTURED,
                cancellation);
    }

    public CompletionStage<ZLinkAuthoritySnapshot> captureStandaloneSource(
            ExpectedParticipant primary,
            ZLinkAggregateFence fence,
            long applicationVersion,
            ZLinkStoreCancellation cancellation) {
        return sourcePhase(
                List.of(primary),
                primary.authorityKey(),
                fence,
                applicationVersion,
                snapshots -> capturedDigest(snapshots, primary.authorityKey(), fence),
                ZLinkAuthoritySnapshot::payload,
                ZLinkAuthorityRelocation.CAPTURED,
                cancellation);
    }

    private static CompletionStage<String> capturedDigest(
            List<ZLinkAuthorityEntry> snapshots, String primaryKey, ZLinkAggregateFence fence) {
        var relocation =
                snapshots.stream()
                        .filter(entry -> entry.key().equals(primaryKey))
                        .findFirst()
                        .orElseThrow(() -> new IllegalStateException("Source authority is absent"))
                        .snapshot()
                        .relocation();
        if (relocation == null || !relocation.relocationId().equals(fence.aggregateId())) {
            return failed(new RelocationDataLostException("source inventory is not sealed"));
        }
        return CompletableFuture.completedFuture(relocation.sourceInventorySha256());
    }

    private CompletionStage<ZLinkAuthoritySnapshot> sourcePhase(
            List<ExpectedParticipant> participants,
            String primaryKey,
            ZLinkAggregateFence fence,
            long applicationVersion,
            Function<List<ZLinkAuthorityEntry>, CompletionStage<String>> seal,
            Function<ZLinkAuthoritySnapshot, byte[]> sourcePayload,
            String phase,
            ZLinkStoreCancellation cancellation) {
        UUID relocationId = fence.aggregateId();
        List<ZLinkAuthorityEntry> entries = new ArrayList<>();
        CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
        for (var participant : participants) {
            reads =
                    reads.thenCompose(
                            ignored ->
                                    authorityStore
                                            .read(participant.authorityKey(), cancellation)
                                            .thenAccept(
                                                    read -> {
                                                        if (!(read
                                                                        instanceof
                                                                        ZLinkAuthoritySnapshot
                                                                                snapshot)
                                                                || snapshot.objectGeneration()
                                                                        != participant
                                                                                .objectGeneration()
                                                                || snapshot
                                                                                .authorityOwnerGeneration()
                                                                        != participant
                                                                                .sourceAuthorityOwnerGeneration())
                                                            throw new IllegalStateException(
                                                                    "Source capture authority fence differs");
                                                        if (participant.storeVersion() != null
                                                                && !participant
                                                                        .storeVersion()
                                                                        .equals(
                                                                                snapshot
                                                                                        .storeVersion())) {
                                                            throw new AuthorityConflictException(
                                                                    new ZLinkAuthorityConflict(
                                                                            snapshot));
                                                        }
                                                        entries.add(
                                                                new ZLinkAuthorityEntry(
                                                                        participant.authorityKey(),
                                                                        snapshot));
                                                    }));
        }
        return reads.thenCompose(ignored -> seal.apply(entries))
                .thenCompose(
                        digest -> {
                            var primary =
                                    entries.stream()
                                            .filter(entry -> entry.key().equals(primaryKey))
                                            .findFirst()
                                            .orElseThrow()
                                            .snapshot();
                            if (entries.stream()
                                    .map(ZLinkAuthorityEntry::snapshot)
                                    .anyMatch(
                                            snapshot ->
                                                    !snapshot.ownerId().equals(primary.ownerId())
                                                            || snapshot.ownerLeaseGeneration()
                                                                    != primary
                                                                            .ownerLeaseGeneration())) {
                                return failed(
                                        new IllegalStateException("Source capture owner differs"));
                            }
                            var previous = primary.relocation();
                            if (previous != null) {
                                if (!previous.relocationId().equals(relocationId)
                                        || !previous.sourceInventorySha256().equals(digest)) {
                                    return failed(
                                            new IllegalStateException(
                                                    "Another relocation owns the authority"));
                                }
                                if (previous.hasReached(phase)
                                        && !previous.phase().equals("aborted")) {
                                    return CompletableFuture.completedFuture(primary);
                                }
                                if (!previous.phase().equals("preparing")) {
                                    return failed(
                                            new IllegalStateException(
                                                    "Source capture phase differs"));
                                }
                                return writeRelocation(
                                        primaryKey,
                                        primary,
                                        sourcePayload.apply(primary),
                                        previous.phase(ZLinkAuthorityRelocation.CAPTURED),
                                        cancellation);
                            }
                            if (!phase.equals("preparing")) {
                                return failed(
                                        new RelocationDataLostException(
                                                "source inventory is not sealed"));
                            }
                            return writeRelocation(
                                    primaryKey,
                                    primary,
                                    sourcePayload.apply(primary),
                                    ZLinkAuthorityRelocation.preparing(
                                            primary,
                                            primary,
                                            relocationId,
                                            digest,
                                            applicationVersion),
                                    cancellation);
                        });
    }

    public CompletionStage<ZLinkAuthorityEntry> readStandaloneSource(
            UUID relocationId, String key, ZLinkStoreCancellation cancellation) {
        return authorityStore
                .read(key, cancellation)
                .thenApply(
                        read -> {
                            if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                                    || snapshot.aggregateGeneration() != 0
                                    || snapshot.relocation() == null
                                    || !snapshot.relocation().relocationId().equals(relocationId)
                                    || !snapshot.relocation().canRestoreStandaloneSource()) {
                                throw new RelocationDataLostException(
                                        "Standalone Actor source is not captured");
                            }
                            return new ZLinkAuthorityEntry(key, snapshot);
                        });
    }

    public record ActorDestination(String spotId, long spotGeneration, int spotKind) {}

    public CompletionStage<Prepared> prepareStandaloneTarget(
            ZLinkAuthorityEntry source,
            ZLinkAuthorityRelocation relocation,
            ActorDestination destination,
            ZLinkStoreCancellation cancellation) {
        var initial = source.snapshot();
        var prepared =
                relocation.equals(initial.relocation())
                        ? CompletableFuture.completedFuture(initial)
                        : writeRelocation(
                                source.key(),
                                initial,
                                relocation,
                                new ZLinkAuthorityRestore.Prepared(
                                        initial.payload(),
                                        new ZLinkLocationOwnerToken(
                                                initial.ownerId(), initial.ownerLeaseGeneration()),
                                        relocation),
                                cancellation);
        return prepared.thenApply(
                snapshot -> {
                    long attempt =
                            ZLinkAuthorityRelocation.integer(
                                    relocation.target().required("attemptGeneration"));
                    return new StandalonePrepared(
                            new ZLinkAggregateFence(relocation.relocationId(), attempt),
                            HexFormat.of().parseHex(relocation.sourceInventorySha256()),
                            new ZLinkAuthorityEntry(source.key(), snapshot),
                            destination);
                });
    }

    public static void verifyStandaloneSource(ZLinkAuthorityEntry source, String originalVersion) {
        var snapshot = source.snapshot();
        String sourceVersion = snapshot.relocation().coordinatorExpectedStoreVersion();
        if (!sourceVersion.equals(originalVersion)) {
            throw new RelocationDataLostException("Standalone Actor source StoreVersion differs");
        }
        String computed =
                HexFormat.of()
                        .formatHex(standaloneSourceDigest(source.key(), snapshot, sourceVersion));
        if (!snapshot.relocation().sourceInventorySha256().equals(computed)) {
            throw new RelocationDataLostException("Standalone Actor source inventory differs");
        }
    }

    public record SealedParticipant(
            ZLinkAuthorityEntry authority,
            String expectedStoreVersion,
            ZLinkAuthorityGenerationTransition ownerTransition,
            byte[] authorityPayload,
            byte[] membershipMutation) {}

    public CompletionStage<List<SealedParticipant>> readSealedInventory(
            ZLinkAggregateFence fence, String primaryKey, ZLinkStoreCancellation cancellation) {
        return authorityStore
                .read(primaryKey, cancellation)
                .thenCompose(
                        read -> {
                            if (!(read instanceof ZLinkAuthoritySnapshot primary)
                                    || primary.relocation() == null
                                    || !primary.relocation()
                                            .relocationId()
                                            .equals(fence.aggregateId())
                                    || !primary.relocation()
                                            .phase()
                                            .equals(ZLinkAuthorityRelocation.CAPTURED)) {
                                return failed(
                                        new RelocationDataLostException(
                                                "source inventory is not captured"));
                            }
                            String digest = primary.relocation().sourceInventorySha256();
                            return authorityStore
                                    .readAggregateInventory(
                                            fence, HexFormat.of().parseHex(digest), cancellation)
                                    .thenCompose(
                                            entries ->
                                                    bindSealedInventory(
                                                            entries,
                                                            primaryKey,
                                                            primary,
                                                            cancellation));
                        });
    }

    private CompletionStage<List<SealedParticipant>> bindSealedInventory(
            List<ZLinkAggregateInventoryStore.StoredParticipant> entries,
            String primaryKey,
            ZLinkAuthoritySnapshot primary,
            ZLinkStoreCancellation cancellation) {
        List<SealedParticipant> result = new ArrayList<>(entries.size());
        CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
        for (var entry : entries) {
            boolean root = entry.authorityKey().equals(primaryKey);
            reads =
                    reads.thenCompose(
                            ignored -> {
                                CompletionStage<ZLinkAuthorityReadResult> authority =
                                        root
                                                ? CompletableFuture.completedFuture(primary)
                                                : authorityStore.read(
                                                        entry.authorityKey(), cancellation);
                                return authority.thenAccept(
                                        read -> {
                                            if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                                                    || !(root
                                                                    ? primary.relocation()
                                                                            .coordinatorExpectedStoreVersion()
                                                                    : snapshot.storeVersion())
                                                            .equals(entry.expectedStoreVersion())
                                                    || !snapshot.ownerId().equals(primary.ownerId())
                                                    || snapshot.ownerLeaseGeneration()
                                                            != primary.ownerLeaseGeneration()) {
                                                throw new RelocationDataLostException(
                                                        "participant authority differs from sealed inventory: "
                                                                + entry.authorityKey());
                                            }
                                            result.add(
                                                    new SealedParticipant(
                                                            new ZLinkAuthorityEntry(
                                                                    entry.authorityKey(), snapshot),
                                                            entry.expectedStoreVersion(),
                                                            entry.ownerTransition(),
                                                            entry.authorityPayload(),
                                                            entry.membershipMutation()));
                                        });
                            });
        }
        return reads.thenApply(
                ignored -> {
                    if (result.stream()
                            .noneMatch(entry -> entry.authority().key().equals(primaryKey))) {
                        throw new RelocationDataLostException(
                                "sealed inventory omits the primary authority");
                    }
                    return List.copyOf(result);
                });
    }

    public CompletionStage<Void> abortSource(
            ExpectedParticipant primary,
            ZLinkAggregateFence fence,
            String ownerId,
            long ownerLeaseGeneration,
            ZLinkStoreCancellation cancellation) {
        return abortPreparedFence(fence, cancellation)
                .thenCompose(
                        ignored ->
                                abortSourceProgress(
                                        primary,
                                        fence.aggregateId(),
                                        ownerId,
                                        ownerLeaseGeneration,
                                        cancellation));
    }

    public CompletionStage<Void> abortSourceProgress(
            ExpectedParticipant primary,
            UUID relocationId,
            String ownerId,
            long ownerLeaseGeneration,
            ZLinkStoreCancellation cancellation) {
        return sourceTerminal(
                primary, relocationId, ownerId, ownerLeaseGeneration, "aborted", cancellation);
    }

    public CompletionStage<Void> clearSourceProgress(
            ExpectedParticipant primary,
            ZLinkAggregateFence fence,
            String ownerId,
            long ownerLeaseGeneration,
            ZLinkStoreCancellation cancellation) {
        return clearStandaloneSourceProgress(
                        primary, fence.aggregateId(), ownerId, ownerLeaseGeneration, cancellation)
                .thenCompose(
                        ignored -> authorityStore.deleteAggregateInventory(fence, cancellation));
    }

    public CompletionStage<Void> clearStandaloneSourceProgress(
            ExpectedParticipant primary,
            UUID relocationId,
            String ownerId,
            long ownerLeaseGeneration,
            ZLinkStoreCancellation cancellation) {
        return sourceTerminal(
                primary, relocationId, ownerId, ownerLeaseGeneration, null, cancellation);
    }

    private CompletionStage<Void> sourceTerminal(
            ExpectedParticipant primary,
            UUID relocationId,
            String ownerId,
            long ownerLeaseGeneration,
            String phase,
            ZLinkStoreCancellation cancellation) {
        return authorityStore
                .read(primary.authorityKey(), cancellation)
                .thenCompose(
                        read -> {
                            if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                                    || snapshot.relocation() == null
                                    || !snapshot.relocation().relocationId().equals(relocationId)
                                    || snapshot.objectGeneration() != primary.objectGeneration()
                                    || snapshot.authorityOwnerGeneration()
                                            != primary.sourceAuthorityOwnerGeneration()
                                    || !snapshot.ownerId().equals(ownerId)
                                    || snapshot.ownerLeaseGeneration() != ownerLeaseGeneration) {
                                return CompletableFuture.completedFuture(null);
                            }
                            if (phase == null && !snapshot.relocation().phase().equals("aborted")) {
                                return failed(
                                        new IllegalStateException(
                                                "Source relocation cleanup requires Aborted"));
                            }
                            return writePhase(
                                            primary.authorityKey(),
                                            snapshot,
                                            phase == null
                                                    ? null
                                                    : snapshot.relocation().phase(phase),
                                            cancellation)
                                    .thenApply(done -> null);
                        });
    }

    /** Publishes only after every new blob has been read back from the Relocation Store. */
    public CompletionStage<ZLinkAuthoritySnapshot> publishCompletion(
            String key,
            ZLinkAuthoritySnapshot expected,
            ZLinkRelocationStore blobs,
            ZLinkRelocationCompletionRecordCodec.Record record,
            List<ZLinkRelocationCompletionRecordCodec.Entry> remainingFailures,
            ZLinkStoreCancellation cancellation) {
        var relocation = expected.relocation();
        var progress = requireCompletion(expected);
        long accounted = (long) record.entries().size() + remainingFailures.size();
        if (!relocation.relocationId().toString().equals(record.relocationId())
                || record.entries().isEmpty()
                || accounted != progress.acceptedRequests()
                || record.entries().size() < progress.completedResults()) {
            return failed(
                    new RelocationDataLostException(
                            "Completion identity or result count differs."));
        }
        try {
            requireCompletionFits(record, remainingFailures);
        } catch (ZLinkFrameworkException failure) {
            return failed(failure);
        }
        var storage = new ZLinkRelocationCompletionBlob(blobs);
        return storage.put(record, relocation.sourceInventorySha256(), cancellation)
                .thenCompose(
                        stored -> {
                            var next =
                                    relocation.withCompletion(
                                            new ZLinkAuthorityRelocation.Completion(
                                                    progress.acceptedRequests(),
                                                    record.entries().size(),
                                                    record.pendingDeliveries(),
                                                    stored.reference(),
                                                    stored.sha256()));
                            return writeRelocation(
                                            key, expected, expected.payload(), next, cancellation)
                                    .exceptionallyCompose(
                                            failure ->
                                                    confirmCompletionPublication(
                                                            key,
                                                            expected,
                                                            next,
                                                            storage,
                                                            unwrap(failure),
                                                            cancellation));
                        });
    }

    public static void requireCompletionFits(
            ZLinkRelocationCompletionRecordCodec.Record record,
            List<ZLinkRelocationCompletionRecordCodec.Entry> remainingFailures) {
        requireCompletionFits(record, remainingFailures, ZLinkRelocationCompletionBlob.MAX_BYTES);
    }

    static void requireCompletionFits(
            ZLinkRelocationCompletionRecordCodec.Record record,
            List<ZLinkRelocationCompletionRecordCodec.Entry> remainingFailures,
            long maximumBytes) {
        if (ZLinkRelocationCompletionRecordCodec.finalSize(record, remainingFailures)
                > maximumBytes) {
            throw new ZLinkFrameworkException(
                    ZLinkFrameworkErrorKind.INTERNAL_FAILURE,
                    "Final relocation completion record exceeds the Relocation Store limit.");
        }
    }

    public CompletionStage<ZLinkRelocationCompletionRecordCodec.Record> readCompletion(
            ZLinkAuthoritySnapshot authority,
            ZLinkRelocationStore blobs,
            ZLinkStoreCancellation cancellation) {
        return readCompletion(authority, new ZLinkRelocationCompletionBlob(blobs), cancellation);
    }

    private static CompletionStage<ZLinkRelocationCompletionRecordCodec.Record> readCompletion(
            ZLinkAuthoritySnapshot authority,
            ZLinkRelocationCompletionBlob storage,
            ZLinkStoreCancellation cancellation) {
        var completion = requireCompletion(authority);
        var relocation = authority.relocation();
        String identity = relocation.relocationId().toString();
        var read =
                completion.reference() == null
                        ? CompletableFuture.completedFuture(
                                new ZLinkRelocationCompletionRecordCodec.Record(
                                        identity, List.of()))
                        : storage.read(
                                completion.reference(),
                                completion.sha256(),
                                relocation.sourceInventorySha256(),
                                cancellation);
        return read.thenApply(
                record -> {
                    if (!identity.equals(record.relocationId())
                            || record.entries().size() != completion.completedResults()
                            || record.pendingDeliveries() != completion.pendingDeliveries()) {
                        throw new RelocationDataLostException(
                                "Completion payload differs from authority.");
                    }
                    return record;
                });
    }

    private CompletionStage<ZLinkAuthoritySnapshot> confirmCompletionPublication(
            String key,
            ZLinkAuthoritySnapshot expected,
            ZLinkAuthorityRelocation candidate,
            ZLinkRelocationCompletionBlob storage,
            Throwable failure,
            ZLinkStoreCancellation cancellation) {
        if (failure instanceof AuthorityConflictException
                || failure instanceof IllegalArgumentException
                || failure instanceof java.util.concurrent.CancellationException
                || (failure instanceof ZLinkFrameworkException framework
                        && framework.kind() == ZLinkFrameworkErrorKind.DATA_LOST)
                || failure instanceof Error
                || cancellation.isCancellationRequested()) {
            return failed(failure);
        }
        String reference = candidate.completion().reference();
        return CompletableFuture.completedFuture(null)
                .thenCompose(ignored -> authorityStore.read(key, cancellation))
                .exceptionallyCompose(
                        readFailure ->
                                failed(
                                        new CompletionPublicationUnknownException(
                                                reference, failure, unwrap(readFailure))))
                .thenCompose(
                        read -> {
                            if (read instanceof ZLinkAuthoritySnapshot observed
                                    && observed.sameIncarnation(expected)
                                    && observed.ownerLeaseGeneration()
                                            == expected.ownerLeaseGeneration()
                                    && observed.relocation() != null
                                    && observed.relocation()
                                            .relocationId()
                                            .equals(candidate.relocationId())
                                    && observed.relocation().completion() != null
                                    && reference.equals(
                                            observed.relocation().completion().reference())) {
                                return readCompletion(observed, storage, cancellation)
                                        .thenApply(record -> observed);
                            }
                            return failed(failure);
                        });
    }

    private static ZLinkAuthorityRelocation.Completion requireCompletion(
            ZLinkAuthoritySnapshot authority) {
        var relocation = authority.relocation();
        var completion = relocation == null ? null : relocation.completion();
        if (completion == null) {
            throw new RelocationDataLostException("Completion authority is missing.");
        }
        return completion;
    }

    private CompletionStage<ZLinkAuthoritySnapshot> writePhase(
            String key,
            ZLinkAuthoritySnapshot snapshot,
            ZLinkAuthorityRelocation relocation,
            ZLinkStoreCancellation cancellation) {
        return writeRelocation(
                key,
                snapshot,
                ZLinkCanonicalRelocationAuthorityStateCodec.applicationPayloadOrOriginal(
                        snapshot.payload()),
                relocation,
                cancellation);
    }

    private CompletionStage<ZLinkAuthoritySnapshot> writeRelocation(
            String key,
            ZLinkAuthoritySnapshot snapshot,
            byte[] payload,
            ZLinkAuthorityRelocation relocation,
            ZLinkStoreCancellation cancellation) {
        return writeRelocation(
                key,
                snapshot,
                relocation,
                ZLinkAuthorityPut.relocation(payload, relocation),
                cancellation);
    }

    private CompletionStage<ZLinkAuthoritySnapshot> writeRelocation(
            String key,
            ZLinkAuthoritySnapshot snapshot,
            ZLinkAuthorityRelocation relocation,
            ZLinkAuthorityMutation mutation,
            ZLinkStoreCancellation cancellation) {
        return CompletableFuture.completedFuture(null)
                .thenCompose(
                        ignored ->
                                authorityStore.compareExchange(
                                        key,
                                        new ZLinkAuthorityExpectFound(snapshot.storeVersion()),
                                        mutation,
                                        cancellation))
                .thenApply(
                        result -> {
                            if (!(result instanceof ZLinkAuthorityStored stored))
                                throw new AuthorityConflictException(result);
                            return new ZLinkAuthoritySnapshot(
                                    stored.storeVersion(),
                                    stored.payload(),
                                    stored.objectGeneration(),
                                    stored.authorityOwnerGeneration(),
                                    stored.ownerId(),
                                    stored.ownerLeaseGeneration(),
                                    stored.allocation(),
                                    snapshot.pendingCreation(),
                                    stored.storeNow(),
                                    relocation,
                                    snapshot.aggregateGeneration());
                        });
    }

    public CompletionStage<Void> advancePublished(
            List<ExpectedParticipant> participants,
            ZLinkAggregateFence fence,
            String phase,
            ZLinkStoreCancellation cancellation) {
        CompletionStage<Void> writes = CompletableFuture.completedFuture(null);
        for (var participant : participants) {
            writes =
                    writes.thenCompose(
                            ignored ->
                                    authorityStore
                                            .read(participant.authorityKey(), cancellation)
                                            .thenCompose(
                                                    read -> {
                                                        if (!(read
                                                                        instanceof
                                                                        ZLinkAuthoritySnapshot
                                                                                snapshot)
                                                                || snapshot.objectGeneration()
                                                                        != participant
                                                                                .objectGeneration()
                                                                || !ownerGenerationAdvanced(
                                                                        participant
                                                                                .sourceAuthorityOwnerGeneration(),
                                                                        snapshot
                                                                                .authorityOwnerGeneration())
                                                                || (snapshot.relocation() != null
                                                                        && !snapshot.relocation()
                                                                                .relocationId()
                                                                                .equals(
                                                                                        fence
                                                                                                .aggregateId())))
                                                            return failed(
                                                                    new IllegalStateException(
                                                                            "Relocation phase authority differs"));
                                                        if (snapshot.relocation() != null
                                                                && snapshot.relocation().aborted()
                                                                && !phase.equals("aborted"))
                                                            return failed(
                                                                    new IllegalStateException(
                                                                            "Relocation was aborted"));
                                                        if (snapshot.relocation() == null
                                                                || snapshot.relocation()
                                                                        .hasReached(phase))
                                                            return CompletableFuture
                                                                    .completedFuture(null);
                                                        return writePhase(
                                                                        participant.authorityKey(),
                                                                        snapshot,
                                                                        snapshot.relocation()
                                                                                .phase(phase),
                                                                        cancellation)
                                                                .thenApply(done -> null);
                                                    }));
        }
        return writes;
    }

    public static byte[] projectAuthorityPayload(
            byte[] payload,
            ZLinkMeshNodeDescriptorKey targetDescriptor,
            long targetGeneration,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkAuthorityGenerationTransition transition) {
        byte[] application =
                ZLinkCanonicalRelocationAuthorityStateCodec.applicationPayloadOrOriginal(payload);
        var actorCodec = ACTOR_PAYLOAD_CODEC;
        var actor = actorCodec.decode(application);
        var spotCodec =
                new systems.zlink.framework.runtime.locations.ZLinkServiceAuthorityPayloadCodec();
        var spot = spotCodec.decode(application);
        if (actor.isEmpty() && spot.isEmpty())
            throw new IllegalArgumentException("Relocation authority payload is invalid");
        if (transition == ZLinkAuthorityGenerationTransition.PRESERVE) {
            String ownerId =
                    actor.isPresent() ? actor.get().ownerId() : spot.orElseThrow().ownerId();
            long lease =
                    actor.isPresent()
                            ? actor.get().ownerLeaseGeneration()
                            : spot.orElseThrow().ownerLeaseGeneration();
            String mesh =
                    actor.isPresent() ? actor.get().meshName() : spot.orElseThrow().meshName();
            var rid = actor.isPresent() ? actor.get().nodeRid() : spot.orElseThrow().nodeRid();
            long generation =
                    actor.isPresent()
                            ? actor.get().nodeGeneration()
                            : spot.orElseThrow().nodeGeneration();
            if (!ownerId.equals(targetOwner.ownerId())
                    || lease != targetOwner.leaseGeneration()
                    || !mesh.equals(targetDescriptor.meshName())
                    || !rid.equals(targetDescriptor.rid())
                    || generation != targetGeneration)
                throw new IllegalArgumentException(
                        "Preserved authority owner differs from target fence");
            return application;
        }
        if (actor.isPresent()) {
            var value = actor.orElseThrow();
            return actorCodec.encode(
                    value.state(),
                    value.stableType(),
                    value.actorId(),
                    value.currentSpotId(),
                    value.currentSpotGeneration(),
                    value.currentSpotKind(),
                    targetOwner.ownerId(),
                    targetOwner.leaseGeneration(),
                    targetDescriptor.meshName(),
                    targetDescriptor.rid(),
                    targetGeneration);
        }
        var value = spot.orElseThrow();
        return value.user().isPresent()
                ? spotCodec.encodeUser(
                        value.state(),
                        value.stableType(),
                        value.spotId(),
                        targetOwner.ownerId(),
                        targetOwner.leaseGeneration(),
                        targetDescriptor.meshName(),
                        targetDescriptor.rid(),
                        targetGeneration)
                : spotCodec.encodeInstance(
                        value.state(),
                        value.stableType(),
                        value.spotId(),
                        targetOwner.ownerId(),
                        targetOwner.leaseGeneration(),
                        targetDescriptor.meshName(),
                        targetDescriptor.rid(),
                        targetGeneration,
                        value.activationRecoveryState());
    }

    private CompletionStage<AggregatePrepared> prepareAuthority(
            Request request, ZLinkStoreCancellation cancellation) {
        List<ZLinkAggregateParticipant> mutations = new ArrayList<>();
        List<ZLinkAuthoritySnapshot> snapshots = new ArrayList<>();
        CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
        for (Participant participant : canonical(request.participants())) {
            reads =
                    reads.thenCompose(
                            ignored ->
                                    authorityStore
                                            .read(participant.authorityKey(), cancellation)
                                            .thenAccept(
                                                    read -> {
                                                        if (!(read
                                                                instanceof
                                                                ZLinkAuthoritySnapshot snapshot))
                                                            throw new RelocationDataLostException(
                                                                    "Relocation source authority is missing");
                                                        snapshots.add(snapshot);
                                                        mutations.add(
                                                                new ZLinkAggregateParticipant(
                                                                        participant.authorityKey(),
                                                                        participant
                                                                                .objectGeneration(),
                                                                        participant
                                                                                .authorityOwnerGeneration(),
                                                                        participant
                                                                                .expectedStoreVersion(),
                                                                        participant
                                                                                .ownerTransition(),
                                                                        participant
                                                                                .applicationAuthorityPayload(),
                                                                        participant
                                                                                .membershipMutation(),
                                                                        null,
                                                                        participant
                                                                                .casStoreVersion()));
                                                    }));
        }
        return reads.thenCompose(
                ignored -> {
                    var captured =
                            snapshots.stream()
                                    .map(ZLinkAuthoritySnapshot::relocation)
                                    .filter(Objects::nonNull)
                                    .filter(
                                            relocation ->
                                                    relocation
                                                            .relocationId()
                                                            .equals(request.aggregateId()))
                                    .findFirst();
                    if (captured.isEmpty()) {
                        mutations.replaceAll(
                                participant ->
                                        new ZLinkAggregateParticipant(
                                                participant.authorityKey(),
                                                participant.objectGeneration(),
                                                participant.sourceAuthorityOwnerGeneration(),
                                                participant.expectedStoreVersion(),
                                                participant.ownerTransition(),
                                                projectAuthorityPayload(
                                                        participant.authorityPayload(),
                                                        request.targetDescriptor(),
                                                        request
                                                                .targetDescriptorLifecycleGeneration(),
                                                        request.targetOwner(),
                                                        participant.ownerTransition()),
                                                participant.membershipMutation(),
                                                null,
                                                participant.casStoreVersion()));
                    }
                    byte[] digest = ZLinkAggregateInventoryStore.digest(mutations);
                    if (captured.isPresent()
                            && !captured.get()
                                    .sourceInventorySha256()
                                    .equals(HexFormat.of().formatHex(digest))) {
                        return failed(
                                new RelocationDataLostException(
                                        "aggregate prepare differs from sealed inventory"));
                    }
                    for (int index = 0; index < mutations.size(); index++) {
                        var participant = mutations.get(index);
                        var snapshot = snapshots.get(index);
                        mutations.set(
                                index,
                                new ZLinkAggregateParticipant(
                                        participant.authorityKey(),
                                        participant.objectGeneration(),
                                        participant.sourceAuthorityOwnerGeneration(),
                                        participant.expectedStoreVersion(),
                                        participant.ownerTransition(),
                                        participant.authorityPayload(),
                                        participant.membershipMutation(),
                                        ZLinkAuthorityRelocation.prepared(
                                                snapshot, request, digest),
                                        participant.casStoreVersion()));
                    }
                    ZLinkAggregatePrepareRequest storeRequest =
                            new ZLinkAggregatePrepareRequest(
                                    request.aggregateId(),
                                    request.aggregateGeneration(),
                                    mutations,
                                    digest,
                                    request.targetDescriptor(),
                                    request.targetDescriptorLifecycleGeneration(),
                                    request.capacityBundle(),
                                    request.targetOwner());
                    ZLinkAggregateFence expectedFence =
                            new ZLinkAggregateFence(
                                    request.aggregateId(), request.aggregateGeneration());
                    CompletionStage<ZLinkAggregatePrepareResult> operation;
                    try {
                        operation = authorityStore.prepareAggregate(storeRequest, cancellation);
                    } catch (RuntimeException failure) {
                        operation = failed(failure);
                    }
                    return operation
                            .handle((result, failure) -> new Attempt<>(result, failure))
                            .thenCompose(
                                    attempt -> {
                                        if (attempt.failure() == null) {
                                            ZLinkAggregateFence fence;
                                            if (attempt.result()
                                                    instanceof ZLinkAggregatePrepared value) {
                                                fence = value.fence();
                                            } else if (attempt.result()
                                                    instanceof
                                                    ZLinkAggregateAlreadyPrepared value) {
                                                fence = value.fence();
                                            } else {
                                                return failed(
                                                        new AuthorityConflictException(
                                                                attempt.result()));
                                            }
                                            return CompletableFuture.completedFuture(
                                                    new AggregatePrepared(fence, request, digest));
                                        }
                                        Throwable original = unwrap(attempt.failure());
                                        return abortAfterAmbiguousPrepare(expectedFence)
                                                .thenCompose(
                                                        safeToResume ->
                                                                safeToResume
                                                                        ? failed(original)
                                                                        : failed(
                                                                                new PreparationOutcomeUnknownException(
                                                                                        "aggregate prepare"
                                                                                                + " outcome could"
                                                                                                + " not be"
                                                                                                + " reconciled",
                                                                                        original,
                                                                                        new AggregatePrepared(
                                                                                                expectedFence,
                                                                                                request,
                                                                                                digest))));
                                    });
                });
    }

    private CompletionStage<Published> commitStandalone(
            StandalonePrepared prepared, ZLinkStoreCancellation cancellation) {
        var source = prepared.authority().snapshot();
        var destination = prepared.destination();
        var target =
                ZLinkAuthorityRelocation.publication(
                        source, prepared.fence().aggregateGeneration());
        var owner =
                new ZLinkLocationOwnerToken(
                        target.targetOwnerId(), target.targetOwnerLeaseGeneration());
        var actor =
                ACTOR_PAYLOAD_CODEC
                        .decode(source.payload())
                        .orElseThrow(
                                () ->
                                        new RelocationDataLostException(
                                                "Standalone Actor source authority payload is invalid"));
        byte[] payload =
                ACTOR_PAYLOAD_CODEC.encode(
                        actor.state(),
                        actor.stableType(),
                        actor.actorId(),
                        destination.spotId(),
                        destination.spotGeneration(),
                        destination.spotKind(),
                        owner.ownerId(),
                        owner.leaseGeneration(),
                        source.allocation().descriptor().meshName(),
                        target.targetNodeRid(),
                        target.targetNodeGeneration());
        String key = prepared.authority().key();
        var mutation =
                new ZLinkAuthorityMutation.NewOwner(
                        payload, source.authorityOwnerGeneration(), source.relocation());
        return CompletableFuture.completedFuture(null)
                .thenCompose(
                        ignored ->
                                authorityStore.compareExchange(
                                        key,
                                        new ZLinkAuthorityExpectFound(source.storeVersion()),
                                        mutation,
                                        cancellation))
                .handle(Attempt::new)
                .thenCompose(
                        attempt -> {
                            if (attempt.failure() == null
                                    && attempt.result() instanceof ZLinkAuthorityStored stored) {
                                return CompletableFuture.completedFuture(
                                        standalonePublished(
                                                prepared, key, stored.authorityOwnerGeneration()));
                            }
                            return authorityStore
                                    .read(key, cancellation)
                                    .thenCompose(
                                            read -> {
                                                if (read instanceof ZLinkAuthoritySnapshot snapshot
                                                        && matchesTargetOwner(
                                                                snapshot,
                                                                new ExpectedParticipant(
                                                                        key,
                                                                        source.objectGeneration(),
                                                                        source
                                                                                .authorityOwnerGeneration()),
                                                                owner)
                                                        && snapshot.relocation() != null
                                                        && snapshot.relocation()
                                                                .hasReached("committed")
                                                        && snapshot.relocation()
                                                                .phase(
                                                                        ZLinkAuthorityRelocation
                                                                                .PREPARED)
                                                                .equals(source.relocation())) {
                                                    return CompletableFuture.completedFuture(
                                                            standalonePublished(
                                                                    prepared,
                                                                    key,
                                                                    snapshot
                                                                            .authorityOwnerGeneration()));
                                                }
                                                if (attempt.failure() != null)
                                                    return failed(unwrap(attempt.failure()));
                                                return failed(
                                                        new AuthorityConflictException(
                                                                attempt.result()));
                                            });
                        });
    }

    private static Published standalonePublished(
            Prepared prepared, String key, long ownerGeneration) {
        return new Published(
                prepared.fence(), prepared.inventoryDigest(), Map.of(key, ownerGeneration));
    }

    private CompletionStage<Published> commitAuthority(
            AggregatePrepared prepared, ZLinkStoreCancellation cancellation) {
        CompletionStage<ZLinkAggregateCommitResult> operation;
        try {
            operation = authorityStore.commitAggregate(prepared.fence(), cancellation);
        } catch (RuntimeException failure) {
            operation = failed(failure);
        }
        return operation
                .handle((result, failure) -> new Attempt<>(result, failure))
                .thenCompose(
                        attempt -> {
                            if (attempt.failure() == null
                                    && (attempt.result() == ZLinkAggregateCommitResult.COMMITTED
                                            || attempt.result()
                                                    == ZLinkAggregateCommitResult
                                                            .ALREADY_COMMITTED)) {
                                return publishedFromAggregateMarker(prepared, cancellation);
                            }
                            Throwable original =
                                    attempt.failure() == null
                                            ? new AuthorityConflictException(attempt.result())
                                            : unwrap(attempt.failure());
                            return isPublished(prepared)
                                    .thenCompose(
                                            published ->
                                                    published
                                                            ? publishedFromAggregateMarker(
                                                                    prepared, cancellation)
                                                            : failed(original));
                        });
    }

    private CompletionStage<Published> publishedFromAggregateMarker(
            AggregatePrepared prepared, ZLinkStoreCancellation cancellation) {
        return requireAggregateProgress(
                        prepared.fence(),
                        prepared.request().targetOwner(),
                        prepared.inventoryDigest(),
                        cancellation)
                .thenCompose(
                        marker ->
                                readPublishedOwnerGenerations(prepared, cancellation)
                                        .thenApply(
                                                generations ->
                                                        new Published(
                                                                prepared.fence(),
                                                                prepared.inventoryDigest(),
                                                                generations)));
    }

    private CompletionStage<Boolean> isPublished(Prepared prepared) {
        return authorityStore
                .readAggregateProgress(prepared.fence(), NEVER_CANCELLED)
                .handle(
                        (read, failure) ->
                                failure == null
                                        && read.isPresent()
                                        && read.get()
                                                .request()
                                                .aggregateId()
                                                .equals(prepared.fence().aggregateId())
                                        && read.get().request().aggregateGeneration()
                                                == prepared.fence().aggregateGeneration()
                                        && Arrays.equals(
                                                read.get().request().inventoryDigest(),
                                                prepared.inventoryDigest()));
    }

    private CompletionStage<Boolean> abortAfterAmbiguousPrepare(ZLinkAggregateFence fence) {
        return authorityStore
                .abortAggregate(fence, NEVER_CANCELLED)
                .handle(
                        (result, failure) ->
                                failure == null
                                        && (result == ZLinkAggregateAbortResult.ABORTED
                                                || result
                                                        == ZLinkAggregateAbortResult
                                                                .ALREADY_ABORTED));
    }

    private static List<Participant> canonical(List<Participant> participants) {
        return participants.stream()
                .sorted(
                        Comparator.comparing(
                                Participant::authorityKey,
                                ZLinkAggregateInventoryStore::compareKeys))
                .toList();
    }

    private static Throwable unwrap(Throwable failure) {
        Throwable current = failure;
        while (current instanceof CompletionException && current.getCause() != null) {
            current = current.getCause();
        }
        return current;
    }

    private static <T> CompletionStage<T> failed(Throwable failure) {
        return CompletableFuture.failedFuture(failure);
    }

    public record Participant(
            String authorityKey,
            ZLinkPlacementObjectKind objectKind,
            long objectGeneration,
            long authorityOwnerGeneration,
            String expectedStoreVersion,
            ZLinkAuthorityGenerationTransition ownerTransition,
            byte[] applicationAuthorityPayload,
            byte[] membershipMutation,
            String casStoreVersion) {
        public Participant(
                String authorityKey,
                ZLinkPlacementObjectKind objectKind,
                long objectGeneration,
                long authorityOwnerGeneration,
                String expectedStoreVersion,
                ZLinkAuthorityGenerationTransition ownerTransition,
                byte[] applicationAuthorityPayload,
                byte[] membershipMutation) {
            this(
                    authorityKey,
                    objectKind,
                    objectGeneration,
                    authorityOwnerGeneration,
                    expectedStoreVersion,
                    ownerTransition,
                    applicationAuthorityPayload,
                    membershipMutation,
                    expectedStoreVersion);
        }

        public Participant {
            if (authorityKey == null
                    || authorityKey.isBlank()
                    || expectedStoreVersion == null
                    || expectedStoreVersion.isBlank()) {
                throw new IllegalArgumentException("participant key and StoreVersion are required");
            }
            Objects.requireNonNull(objectKind, "objectKind");
            Objects.requireNonNull(ownerTransition, "ownerTransition");
            if (objectGeneration <= 0 || authorityOwnerGeneration <= 0) {
                throw new IllegalArgumentException("participant generations must be positive");
            }
            applicationAuthorityPayload =
                    Objects.requireNonNull(
                                    applicationAuthorityPayload, "applicationAuthorityPayload")
                            .clone();
            membershipMutation =
                    Objects.requireNonNull(membershipMutation, "membershipMutation").clone();
        }

        @Override
        public byte[] applicationAuthorityPayload() {
            return applicationAuthorityPayload.clone();
        }

        @Override
        public byte[] membershipMutation() {
            return membershipMutation.clone();
        }
    }

    public record Request(
            UUID aggregateId,
            long aggregateGeneration,
            long targetAttemptGeneration,
            List<Participant> participants,
            byte[] root,
            ZLinkMeshNodeDescriptorKey targetDescriptor,
            long targetDescriptorLifecycleGeneration,
            ZLinkPlacementCapacityBundle capacityBundle,
            ZLinkLocationOwnerToken targetOwner,
            String coordinatorExpectedStoreVersion) {
        public Request {
            Objects.requireNonNull(aggregateId, "aggregateId");
            if (aggregateId.equals(new UUID(0, 0))
                    || aggregateGeneration <= 0
                    || aggregateGeneration == Long.MAX_VALUE
                    || targetAttemptGeneration <= 0
                    || targetDescriptorLifecycleGeneration == 0) {
                throw new IllegalArgumentException(
                        "aggregate, attempt, and lifecycle generations are invalid");
            }
            participants = List.copyOf(Objects.requireNonNull(participants, "participants"));
            if (participants.isEmpty()) {
                throw new IllegalArgumentException("participants must contain at least one entry");
            }
            Set<String> keys = new HashSet<>();
            for (Participant participant : participants) {
                if (!keys.add(participant.authorityKey())) {
                    throw new IllegalArgumentException("participant authority keys must be unique");
                }
            }
            root = Objects.requireNonNull(root, "root").clone();
            if (root.length == 0) {
                throw new IllegalArgumentException("root must not be empty");
            }
            Objects.requireNonNull(targetDescriptor, "targetDescriptor");
            Objects.requireNonNull(capacityBundle, "capacityBundle");
            Objects.requireNonNull(targetOwner, "targetOwner");
            Objects.requireNonNull(
                    coordinatorExpectedStoreVersion, "coordinatorExpectedStoreVersion");
            if (targetOwner.ownerId() == null
                    || targetOwner.ownerId().isBlank()
                    || targetOwner.leaseGeneration() <= 0) {
                throw new IllegalArgumentException("target owner token is invalid");
            }
        }

        @Override
        public byte[] root() {
            return root.clone();
        }

        /** Framework-issued identity for the immutable canonical root. */
        public String relocationReference() {
            return aggregateId.toString();
        }

        public long relocationChecksumCrc32c() {
            CRC32C checksum = new CRC32C();
            checksum.update(root, 0, root.length);
            return checksum.getValue();
        }
    }

    public sealed interface Prepared permits AggregatePrepared, StandalonePrepared {
        ZLinkAggregateFence fence();

        byte[] inventoryDigest();

        String expectedCommitVersion(String key);
    }

    public record StandalonePrepared(
            ZLinkAggregateFence fence,
            byte[] inventoryDigest,
            ZLinkAuthorityEntry authority,
            ActorDestination destination)
            implements Prepared {
        public StandalonePrepared {
            inventoryDigest = inventoryDigest.clone();
        }

        @Override
        public byte[] inventoryDigest() {
            return inventoryDigest.clone();
        }

        @Override
        public String expectedCommitVersion(String key) {
            if (!authority.key().equals(key)) {
                throw new IllegalArgumentException(
                        "Unexpected standalone Actor authority key: " + key);
            }
            return authority.snapshot().storeVersion();
        }
    }

    public record AggregatePrepared(
            ZLinkAggregateFence fence, Request request, byte[] inventoryDigest)
            implements Prepared {
        public AggregatePrepared {
            inventoryDigest = inventoryDigest.clone();
        }

        @Override
        public byte[] inventoryDigest() {
            return inventoryDigest.clone();
        }

        @Override
        public String expectedCommitVersion(String key) {
            return request.participants().stream()
                    .filter(participant -> participant.authorityKey().equals(key))
                    .findFirst()
                    .orElseThrow(
                            () ->
                                    new IllegalArgumentException(
                                            "Unexpected aggregate authority key: " + key))
                    .casStoreVersion();
        }
    }

    public record Published(
            ZLinkAggregateFence fence,
            byte[] inventoryDigest,
            Map<String, Long> targetOwnerGenerations) {
        public Published {
            inventoryDigest = inventoryDigest.clone();
            targetOwnerGenerations = immutableOwnerGenerations(targetOwnerGenerations);
        }

        public long targetOwnerGeneration(String authorityKey) {
            return ownerGeneration(targetOwnerGenerations, authorityKey);
        }

        @Override
        public byte[] inventoryDigest() {
            return inventoryDigest.clone();
        }
    }

    /** The prepare and commit results already owned by the target attempt. */
    public record TargetIngressAuthority(
            Supplier<Prepared> prepared, Supplier<Published> committed) {}

    /** Checks the exact target attempt's authority. */
    public CompletionStage<Boolean> confirmTargetIngress(
            TargetIngressAuthority stage,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkLocationOwnerToken sourceOwner,
            ZLinkMeshNodeDescriptorKey targetNode,
            long targetNodeGeneration,
            RoutingId sourceNode,
            long sourceNodeGeneration,
            ExpectedParticipant participant,
            long authorityGeneration,
            ZLinkStoreCancellation cancellation) {
        return authorityStore
                .read(participant.authorityKey(), cancellation)
                .thenApply(
                        read -> {
                            if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                                    || !matchesTargetOwner(snapshot, participant, targetOwner)
                                    || snapshot.allocation().state()
                                            != ZLinkPlacementAllocationState.ACTIVE
                                    || snapshot.authorityOwnerGeneration() != authorityGeneration
                                    || !snapshot.allocation().descriptor().equals(targetNode)
                                    || snapshot.allocation().descriptorLifecycleGeneration()
                                            != targetNodeGeneration) {
                                return false;
                            }
                            return matchesStageAuthority(
                                            stage,
                                            fence,
                                            snapshot,
                                            participant,
                                            targetOwner,
                                            sourceOwner,
                                            sourceNode,
                                            sourceNodeGeneration,
                                            targetNode)
                                    && ownerLeaseValid.test(targetOwner);
                        });
    }

    private static boolean matchesStageAuthority(
            TargetIngressAuthority stage,
            ZLinkAggregateFence fence,
            ZLinkAuthoritySnapshot snapshot,
            ExpectedParticipant participant,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkLocationOwnerToken sourceOwner,
            RoutingId sourceNode,
            long sourceNodeGeneration,
            ZLinkMeshNodeDescriptorKey targetNode) {
        var relocation = snapshot.relocation();
        if (relocation == null) {
            // Normalization removes the relocation proof from Store. The exact commit result
            // identifies the owner generation this stage published.
            var committed = stage.committed().get();
            return committed != null
                    && committed.fence().equals(fence)
                    && Objects.equals(
                            committed.targetOwnerGenerations().get(participant.authorityKey()),
                            snapshot.authorityOwnerGeneration());
        }
        var prepared = stage.prepared().get();
        var publication = publicationForAttempt(snapshot, fence, targetOwner);
        return prepared != null
                && prepared.fence().equals(fence)
                && relocation.hasReached("committed")
                && publication != null
                && publication.targetAttemptGeneration() == fence.aggregateGeneration()
                && publication.sourceOwnerId().equals(sourceOwner.ownerId())
                && publication.sourceOwnerLeaseGeneration() == sourceOwner.leaseGeneration()
                && publication.sourceNodeRid().equals(sourceNode)
                && publication.sourceNodeGeneration() == sourceNodeGeneration
                && publication.targetNodeRid().equals(targetNode.rid())
                && java.util.HexFormat.of()
                        .formatHex(prepared.inventoryDigest())
                        .equals(relocation.sourceInventorySha256());
    }

    public CompletionStage<ZLinkAuthoritySnapshot> readStandaloneTarget(
            ExpectedParticipant participant,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkStoreCancellation cancellation) {
        return authorityStore
                .read(participant.authorityKey(), cancellation)
                .thenApply(
                        read -> {
                            var publication =
                                    targetPublication(read, participant, fence, targetOwner);
                            if (publication == null
                                    || publication.targetAttemptGeneration()
                                            != fence.aggregateGeneration()
                                    || !(read instanceof ZLinkAuthoritySnapshot snapshot)
                                    || snapshot.relocation() == null
                                    || !snapshot.relocation().hasReached("committed")) {
                                throw new RelocationDataLostException(
                                        "Standalone Actor target authority differs");
                            }
                            return snapshot;
                        });
    }

    public CompletionStage<Void> finishStandaloneTarget(
            ExpectedParticipant participant,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken owner,
            ZLinkStoreCancellation cancellation) {
        return finishPublishedPhases(List.of(participant), fence, cancellation)
                .thenCompose(
                        ignored -> readStandaloneTarget(participant, fence, owner, cancellation))
                .thenCompose(
                        snapshot ->
                                writePhase(
                                        participant.authorityKey(), snapshot, null, cancellation))
                .thenApply(ignored -> null);
    }

    /** Reads provider-issued owner generations after a target commit. */
    public CompletionStage<Map<String, Long>> readTargetOwnerGenerations(
            List<ExpectedParticipant> participants,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkStoreCancellation cancellation) {
        return readTargetAuthorities(participants, fence, targetOwner, cancellation)
                .thenApply(
                        snapshots ->
                                snapshots.entrySet().stream()
                                        .collect(
                                                Collectors.toUnmodifiableMap(
                                                        Map.Entry::getKey,
                                                        entry ->
                                                                entry.getValue()
                                                                        .authorityOwnerGeneration())));
    }

    public CompletionStage<Map<String, ZLinkAuthoritySnapshot>> readTargetAuthorities(
            List<ExpectedParticipant> participants,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner,
            ZLinkStoreCancellation cancellation) {
        List<ExpectedParticipant> expected =
                List.copyOf(Objects.requireNonNull(participants, "participants"));
        Objects.requireNonNull(fence, "fence");
        Objects.requireNonNull(targetOwner, "targetOwner");
        Objects.requireNonNull(cancellation, "cancellation");
        if (expected.isEmpty()) {
            throw new IllegalArgumentException("target owner generations require participants");
        }
        return requireAggregateProgress(fence, targetOwner, null, cancellation)
                .thenCompose(
                        marker -> {
                            Map<String, ZLinkAuthoritySnapshot> snapshots = new LinkedHashMap<>();
                            CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
                            for (ExpectedParticipant participant : expected) {
                                reads =
                                        reads.thenCompose(
                                                ignored ->
                                                        authorityStore
                                                                .read(
                                                                        participant.authorityKey(),
                                                                        cancellation)
                                                                .thenAccept(
                                                                        read -> {
                                                                            var publication =
                                                                                    targetPublication(
                                                                                            read,
                                                                                            participant,
                                                                                            fence,
                                                                                            targetOwner);
                                                                            if (publication == null
                                                                                    || !publication
                                                                                            .targetNodeRid()
                                                                                            .equals(
                                                                                                    marker.request()
                                                                                                            .targetDescriptor()
                                                                                                            .rid())) {
                                                                                throw new RelocationDataLostException(
                                                                                        "target owner generation differs: "
                                                                                                + participant
                                                                                                        .authorityKey());
                                                                            }
                                                                            snapshots.put(
                                                                                    participant
                                                                                            .authorityKey(),
                                                                                    (ZLinkAuthoritySnapshot)
                                                                                            read);
                                                                        }));
                            }
                            return reads.thenApply(ignored -> Map.copyOf(snapshots));
                        });
    }

    private static ZLinkCanonicalRelocationAuthorityStateCodec.Published targetPublication(
            ZLinkAuthorityReadResult read,
            ExpectedParticipant participant,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner) {
        if (!(read instanceof ZLinkAuthoritySnapshot snapshot)
                || !matchesTargetOwner(snapshot, participant, targetOwner)) return null;
        return publicationForAttempt(snapshot, fence, targetOwner);
    }

    private static ZLinkCanonicalRelocationAuthorityStateCodec.Published publicationForAttempt(
            ZLinkAuthoritySnapshot snapshot,
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner) {
        var publication =
                ZLinkAuthorityRelocation.publication(snapshot, fence.aggregateGeneration());
        return publication != null
                        && publication.aggregateId().equals(fence.aggregateId())
                        && publication.aggregateGeneration() == fence.aggregateGeneration()
                        && publication.targetOwnerId().equals(targetOwner.ownerId())
                        && publication.targetOwnerLeaseGeneration() == targetOwner.leaseGeneration()
                        && publication.targetNodeGeneration()
                                == snapshot.allocation().descriptorLifecycleGeneration()
                ? publication
                : null;
    }

    private static boolean matchesTargetOwner(
            ZLinkAuthoritySnapshot snapshot,
            ExpectedParticipant participant,
            ZLinkLocationOwnerToken targetOwner) {
        return snapshot.objectGeneration() == participant.objectGeneration()
                && ownerGenerationAdvanced(
                        participant.sourceAuthorityOwnerGeneration(),
                        snapshot.authorityOwnerGeneration())
                && snapshot.ownerId().equals(targetOwner.ownerId())
                && snapshot.ownerLeaseGeneration() == targetOwner.leaseGeneration();
    }

    private CompletionStage<Map<String, Long>> readPublishedOwnerGenerations(
            AggregatePrepared prepared, ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(cancellation, "cancellation");
        Map<String, Long> generations = new LinkedHashMap<>();
        CompletionStage<Void> reads = CompletableFuture.completedFuture(null);
        for (Participant participant : prepared.request().participants()) {
            reads =
                    reads.thenCompose(
                            ignored ->
                                    authorityStore
                                            .read(participant.authorityKey(), cancellation)
                                            .thenCompose(
                                                    read -> {
                                                        if (!(read
                                                                        instanceof
                                                                        ZLinkAuthoritySnapshot
                                                                                snapshot)
                                                                || snapshot.objectGeneration()
                                                                        != participant
                                                                                .objectGeneration()
                                                                || !ownerGenerationMatches(
                                                                        participant,
                                                                        snapshot
                                                                                .authorityOwnerGeneration())
                                                                || !snapshot.ownerId()
                                                                        .equals(
                                                                                prepared.request()
                                                                                        .targetOwner()
                                                                                        .ownerId())
                                                                || snapshot.ownerLeaseGeneration()
                                                                        != prepared.request()
                                                                                .targetOwner()
                                                                                .leaseGeneration()) {
                                                            return failed(
                                                                    new RelocationDataLostException(
                                                                            "committed relocation"
                                                                                    + " owner"
                                                                                    + " generation"
                                                                                    + " differs: "
                                                                                    + participant
                                                                                            .authorityKey()));
                                                        }
                                                        var payload =
                                                                ZLinkAuthorityRelocation
                                                                        .publication(
                                                                                snapshot,
                                                                                prepared.fence()
                                                                                        .aggregateGeneration());
                                                        if (payload == null
                                                                || !payload.aggregateId()
                                                                        .equals(
                                                                                prepared.fence()
                                                                                        .aggregateId())
                                                                || payload.aggregateGeneration()
                                                                        != prepared.fence()
                                                                                .aggregateGeneration()
                                                                || !payload.targetOwnerId()
                                                                        .equals(
                                                                                prepared.request()
                                                                                        .targetOwner()
                                                                                        .ownerId())
                                                                || payload
                                                                                .targetOwnerLeaseGeneration()
                                                                        != prepared.request()
                                                                                .targetOwner()
                                                                                .leaseGeneration()) {
                                                            return failed(
                                                                    new RelocationDataLostException(
                                                                            "committed relocation"
                                                                                    + " publication"
                                                                                    + " differs: "
                                                                                    + participant
                                                                                            .authorityKey()));
                                                        }
                                                        generations.put(
                                                                participant.authorityKey(),
                                                                snapshot
                                                                        .authorityOwnerGeneration());
                                                        return CompletableFuture.completedFuture(
                                                                null);
                                                    }));
        }
        return reads.thenApply(ignored -> Map.copyOf(generations));
    }

    private static boolean ownerGenerationMatches(Participant participant, long actualGeneration) {
        return participant.ownerTransition() == ZLinkAuthorityGenerationTransition.PRESERVE
                ? actualGeneration == participant.authorityOwnerGeneration()
                : ownerGenerationAdvanced(participant.authorityOwnerGeneration(), actualGeneration);
    }

    private static boolean ownerGenerationAdvanced(long sourceGeneration, long targetGeneration) {
        return sourceGeneration != Long.MAX_VALUE && targetGeneration > sourceGeneration;
    }

    private CompletionStage<ZLinkAggregateProgressSnapshot> requireAggregateProgress(
            ZLinkAggregateFence fence,
            ZLinkLocationOwnerToken targetOwner,
            byte[] expectedInventoryDigest,
            ZLinkStoreCancellation cancellation) {
        return authorityStore
                .readAggregateProgress(fence, cancellation)
                .thenCompose(
                        value -> {
                            if (value.isEmpty()) {
                                return failed(
                                        new RelocationDataLostException(
                                                "committed aggregate progress marker is missing"));
                            }
                            ZLinkAggregateProgressSnapshot marker = value.get();
                            boolean valid =
                                    marker.fence().equals(fence)
                                            && marker.request().targetOwner().equals(targetOwner)
                                            && (expectedInventoryDigest == null
                                                    || Arrays.equals(
                                                            marker.request().inventoryDigest(),
                                                            expectedInventoryDigest));
                            return valid
                                    ? CompletableFuture.completedFuture(marker)
                                    : failed(
                                            new RelocationDataLostException(
                                                    "aggregate progress marker fence differs"));
                        });
    }

    private static Map<String, Long> immutableOwnerGenerations(Map<String, Long> generations) {
        Objects.requireNonNull(generations, "targetOwnerGenerations");
        if (generations.isEmpty()
                || generations.entrySet().stream()
                        .anyMatch(
                                entry ->
                                        entry.getKey() == null
                                                || entry.getKey().isBlank()
                                                || entry.getValue() == null
                                                || entry.getValue() <= 0)) {
            throw new IllegalArgumentException("target owner generations are invalid");
        }
        return Map.copyOf(generations);
    }

    private static long ownerGeneration(Map<String, Long> generations, String authorityKey) {
        Long generation = generations.get(Objects.requireNonNull(authorityKey, "authorityKey"));
        if (generation == null) {
            throw new IllegalArgumentException(
                    "authority key is absent from owner generations: " + authorityKey);
        }
        return generation;
    }

    public static final class AuthorityConflictException extends RuntimeException {
        private final Object result;

        public AuthorityConflictException(Object result) {
            super(
                    "aggregate relocation authority operation was rejected: "
                            + (result == null ? "null" : result.getClass().getSimpleName()));
            this.result = result;
        }

        Object result() {
            return result;
        }
    }

    public static final class RelocationDataLostException extends ZLinkFrameworkException {
        public RelocationDataLostException(String message) {
            this(message, null);
        }

        RelocationDataLostException(String message, Throwable cause) {
            super(ZLinkFrameworkErrorKind.DATA_LOST, message, cause);
        }
    }

    public static final class CompletionPublicationUnknownException extends RuntimeException {
        private final String reference;

        CompletionPublicationUnknownException(
                String reference, Throwable writeFailure, Throwable readFailure) {
            super("Completion publication could not be read back.", readFailure);
            this.reference = reference;
            addSuppressed(writeFailure);
        }

        public String reference() {
            return reference;
        }
    }

    /** The source seal must remain closed until recovery resolves prepare. */
    public static final class PreparationOutcomeUnknownException extends RuntimeException {
        private final Prepared prepared;

        public PreparationOutcomeUnknownException(
                String message, Throwable cause, Prepared prepared) {
            super(message, cause);
            this.prepared = Objects.requireNonNull(prepared, "prepared");
        }

        public Prepared prepared() {
            return prepared;
        }
    }

    private record Attempt<T>(T result, Throwable failure) {}
}
