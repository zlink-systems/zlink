package systems.zlink.framework.runtime.locations;

import systems.zlink.framework.errors.ZLinkConfigurationException;
import systems.zlink.framework.errors.ZLinkFrameworkErrorKind;
import systems.zlink.framework.errors.ZLinkFrameworkException;
import systems.zlink.framework.locations.*;
import systems.zlink.framework.runtime.internal.execution.ZLinkStateLane;
import systems.zlink.framework.runtime.internal.locations.*;
import systems.zlink.framework.runtime.internal.locations.ZLinkAuthorityRestore;
import systems.zlink.framework.runtime.internal.locations.ZLinkPendingObjectCreation;

import java.time.Clock;
import java.time.Instant;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Objects;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.function.Predicate;
import java.util.function.Supplier;

final class ZLinkInMemoryAuthorityStore {
    private final ZLinkStateLane stateLane;
    private final Clock clock;
    private final Predicate<ZLinkLocationOwnerToken> ownerLeaseIsLive;
    private final ZLinkOwnerLeaseWaitTracker ownerLeaseWait;
    private final DescriptorLookup descriptorLookup;
    private final Map<String, Row> rows = new HashMap<>();
    private final Map<String, ReservationState> reservations = new HashMap<>();
    private final Map<ZLinkCreationOperationIdentity, ZLinkCreationOperationTerminal>
            creationTerminals = new HashMap<>();
    private final Map<UUID, AggregateState> aggregates = new HashMap<>();
    private final Map<String, byte[]> membershipMutations = new HashMap<>();
    private final Map<ZLinkMeshNodeDescriptorKey, CapacityCounters> allocationCounters =
            new HashMap<>();
    private long revision;
    private long objectGeneration;
    private long authorityOwnerGeneration;

    ZLinkInMemoryAuthorityStore(Clock clock, Predicate<ZLinkLocationOwnerToken> ownerLeaseIsLive) {
        this(
                new ZLinkStateLane(),
                clock,
                ownerLeaseIsLive,
                key -> null,
                new ZLinkOwnerLeaseWaitTracker(System::nanoTime, java.time.Duration.ZERO));
    }

    ZLinkInMemoryAuthorityStore(
            Clock clock,
            Predicate<ZLinkLocationOwnerToken> ownerLeaseIsLive,
            DescriptorLookup descriptorLookup) {
        this(
                new ZLinkStateLane(),
                clock,
                ownerLeaseIsLive,
                descriptorLookup,
                new ZLinkOwnerLeaseWaitTracker(System::nanoTime, java.time.Duration.ZERO));
    }

    ZLinkInMemoryAuthorityStore(
            ZLinkStateLane stateLane,
            Clock clock,
            Predicate<ZLinkLocationOwnerToken> ownerLeaseIsLive,
            DescriptorLookup descriptorLookup,
            ZLinkOwnerLeaseWaitTracker ownerLeaseWait) {
        this.stateLane = stateLane;
        this.clock = clock;
        this.ownerLeaseIsLive = ownerLeaseIsLive;
        this.descriptorLookup = descriptorLookup;
        this.ownerLeaseWait = ownerLeaseWait;
    }

    public CompletionStage<ZLinkAuthorityReadResult> read(
            String key, ZLinkStoreCancellation cancellation) {
        return stateLane.runNowOrQueue(
                () -> {
                    Instant now = clock.instant();
                    Row row = rows.get(key);
                    return row == null ? new ZLinkAuthorityMissing(now) : snapshot(row, now);
                });
    }

    CompletionStage<Long> removeAllByOwner(ZLinkLocationOwnerToken owner) {
        return inStateLane(
                () -> {
                    long removed = 0;
                    var iterator = rows.entrySet().iterator();
                    while (iterator.hasNext()) {
                        var entry = iterator.next();
                        var row = entry.getValue();
                        if (!row.owner.equals(owner)) continue;
                        if (row.allocation.state() == ZLinkPlacementAllocationState.ACTIVE)
                            adjustActive(row.allocation, row.allocation.capacityBundle(), -1);
                        else adjustPending(row.allocation, row.allocation.capacityBundle(), -1);
                        iterator.remove();
                        removed++;
                    }
                    return completed(removed);
                });
    }

    public CompletionStage<ZLinkAuthorityWriteResult> compareExchange(
            String key,
            ZLinkAuthorityExpectation expectation,
            ZLinkAuthorityMutation mutation,
            ZLinkStoreCancellation cancellation) {
        return stateLane.runNowOrQueue(
                () -> compareExchangeOnLane(key, expectation, mutation, cancellation));
    }

    private ZLinkAuthorityWriteResult compareExchangeOnLane(
            String key,
            ZLinkAuthorityExpectation expectation,
            ZLinkAuthorityMutation mutation,
            ZLinkStoreCancellation cancellation) {
        Instant now = clock.instant();
        Row current = rows.get(key);
        if (!matches(current, expectation) || current == null) {
            return new ZLinkAuthorityConflict(
                    current == null ? new ZLinkAuthorityMissing(now) : snapshot(current, now));
        }
        if (mutation instanceof ZLinkAuthorityMutation.NewOwner move) {
            return publishStandaloneActor(key, current, move, now);
        }
        if (current.allocation.state() != ZLinkPlacementAllocationState.ACTIVE
                || (!(mutation instanceof ZLinkAuthorityRestore)
                        && !(mutation instanceof ZLinkAuthorityPut preserve
                                && preserve.preserved() != null)
                        && !ownerLeaseIsLive.test(current.owner))) {
            return new ZLinkAuthorityConflict(
                    snapshot(current, now), ZLinkFrameworkErrorKind.UNAVAILABLE);
        }
        if (mutation instanceof ZLinkAuthorityPut preserve && preserve.preserved() != null) {
            var descriptor = descriptorLookup.find(current.allocation.descriptor());
            if (current.relocation != null
                    || participantIsPrepared(key)
                    || !preserve.matchesPreserved(snapshot(current, now))
                    || !snapshot(current, now).steadyReady()
                    || !preserve.replacementOwner().ownerId().equals(current.owner.ownerId())
                    || preserve.replacementOwner().leaseGeneration()
                            == current.owner.leaseGeneration()
                    || descriptor == null
                    || descriptor.lifecycleGeneration()
                            != current.allocation.descriptorLifecycleGeneration()
                    || !descriptor.ownerId().equals(current.owner.ownerId())
                    || !ownerLeaseIsLive.test(preserve.replacementOwner()))
                return new ZLinkAuthorityConflict(snapshot(current, now));
            if (revision == Long.MAX_VALUE) return new ZLinkAuthorityGenerationExhausted();
            Row stored =
                    new Row(
                            nextVersion(),
                            preserve.payload(),
                            current.objectGeneration,
                            current.authorityOwnerGeneration,
                            preserve.replacementOwner(),
                            current.allocation);
            rows.put(key, stored);
            return stored(stored, now);
        }
        if (mutation instanceof ZLinkAuthorityDelete) {
            adjustActive(current.allocation, current.allocation.capacityBundle(), -1);
            rows.remove(key);
            return new ZLinkAuthorityDeleted(nextVersion(), now);
        }
        if (mutation instanceof ZLinkAuthorityRestore restore) {
            if (!current.owner.equals(restore.expectedOwner())) {
                return new ZLinkAuthorityConflict(snapshot(current, now));
            }
            var membershipFailure = spotMembershipFailure(current.payload, restore.payload(), null);
            if (membershipFailure != null)
                return new ZLinkAuthorityConflict(snapshot(current, now), membershipFailure);
            if (revision == Long.MAX_VALUE) {
                return new ZLinkAuthorityGenerationExhausted();
            }
            Row stored =
                    new Row(
                            nextVersion(),
                            restore.payload(),
                            current.objectGeneration,
                            current.authorityOwnerGeneration,
                            current.owner,
                            current.allocation,
                            restore instanceof ZLinkAuthorityRestore.Prepared prepared
                                    ? prepared.relocation()
                                    : current.relocation);
            rows.put(key, stored);
            return stored(stored, now);
        }
        byte[] reincarnatePayload = ZLinkAuthorityMutation.reincarnatePayload(mutation);
        var membershipFailure =
                spotMembershipFailure(
                        current.payload,
                        reincarnatePayload != null
                                ? reincarnatePayload
                                : ((ZLinkAuthorityPut) mutation).payload(),
                        null);
        if (membershipFailure != null)
            return new ZLinkAuthorityConflict(snapshot(current, now), membershipFailure);
        if (revision == Long.MAX_VALUE
                || (reincarnatePayload != null
                        && (objectGeneration == Long.MAX_VALUE
                                || authorityOwnerGeneration == Long.MAX_VALUE))) {
            return new ZLinkAuthorityGenerationExhausted();
        }
        Row stored =
                new Row(
                        nextVersion(),
                        reincarnatePayload != null
                                ? reincarnatePayload
                                : ((ZLinkAuthorityPut) mutation).payload(),
                        reincarnatePayload != null ? ++objectGeneration : current.objectGeneration,
                        reincarnatePayload != null
                                ? ++authorityOwnerGeneration
                                : current.authorityOwnerGeneration,
                        current.owner,
                        current.allocation,
                        reincarnatePayload != null
                                ? null
                                : ((ZLinkAuthorityPut) mutation).replaceRelocation()
                                        ? ((ZLinkAuthorityPut) mutation).relocation()
                                        : current.relocation);
        rows.put(key, stored);
        return stored(stored, now);
    }

    private ZLinkAuthorityWriteResult publishStandaloneActor(
            String key, Row current, ZLinkAuthorityMutation.NewOwner move, Instant now) {
        var source = current.allocation();
        if (source.state() != ZLinkPlacementAllocationState.ACTIVE
                || source.objectKind() != ZLinkPlacementObjectKind.ACTOR
                || participantIsPrepared(key)
                || !move.matches(current.authorityOwnerGeneration, current.relocation)) {
            return new ZLinkAuthorityConflict(snapshot(current, now));
        }
        var target = move.allocation(source);
        var owner = move.owner();
        var descriptor = descriptorLookup.find(target.descriptor());
        if (!ownerLeaseIsLive.test(owner)
                || descriptor == null
                || !canReserve(target.descriptor(), descriptor, target.capacityBundle())) {
            return new ZLinkAuthorityConflict(
                    snapshot(current, now), ZLinkFrameworkErrorKind.UNAVAILABLE);
        }
        if (revision == Long.MAX_VALUE || authorityOwnerGeneration == Long.MAX_VALUE) {
            return new ZLinkAuthorityGenerationExhausted();
        }
        adjustActive(source, source.capacityBundle(), -1);
        adjustActive(target, target.capacityBundle(), 1);
        var next =
                new Row(
                        nextVersion(),
                        move.payload(),
                        current.objectGeneration,
                        ++authorityOwnerGeneration,
                        owner,
                        target,
                        move.prepared().phase("committed"));
        rows.put(key, next);
        return stored(next, now);
    }

    public CompletionStage<ZLinkAuthorityScanResult> list(
            String prefix,
            Optional<ZLinkAuthorityScanCursor> cursor,
            int limit,
            ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    if (limit <= 0) {
                        throw new IllegalArgumentException("authority scan limit must be positive");
                    }
                    int offset = cursor.map(value -> Integer.parseInt(value.encoded())).orElse(0);
                    List<Map.Entry<String, Row>> ordered =
                            rows.entrySet().stream()
                                    .filter(entry -> entry.getKey().startsWith(prefix))
                                    .sorted(Map.Entry.comparingByKey())
                                    .toList();
                    List<ZLinkAuthorityEntry> items = new ArrayList<>();
                    Instant now = clock.instant();
                    for (int index = offset;
                            index < ordered.size() && items.size() < limit;
                            index++) {
                        var entry = ordered.get(index);
                        items.add(
                                new ZLinkAuthorityEntry(
                                        entry.getKey(), snapshot(entry.getValue(), now)));
                    }
                    int next = offset + items.size();
                    return completed(
                            new ZLinkAuthorityPage(
                                    items,
                                    next < ordered.size()
                                            ? Optional.of(
                                                    new ZLinkAuthorityScanCursor(
                                                            Integer.toString(next)))
                                            : Optional.empty()));
                });
    }

    private ZLinkFrameworkErrorKind spotMembershipFailure(
            byte[] previousPayload, byte[] payload, AggregateState owningAggregate) {
        var actor = new ZLinkActorAuthorityPayloadCodec().decode(payload);
        if (actor.isEmpty()) return null;
        var membership = actor.get();
        var previous = new ZLinkActorAuthorityPayloadCodec().decode(previousPayload);
        if (previous.isPresent()
                && previous.get().state() == ZLinkActorAuthorityPayloadCodec.State.READY
                && previous.get().currentSpotKind() == membership.currentSpotKind()
                && previous.get().currentSpotId().equals(membership.currentSpotId())
                && previous.get().currentSpotGeneration() == membership.currentSpotGeneration())
            return null;
        if (owningAggregate == null
                && participantIsPrepared(ZLinkAuthorityKeyCodec.actor(membership.actorId())))
            return ZLinkFrameworkErrorKind.UNAVAILABLE;
        if (membership.currentSpotKind()
                != systems.zlink.framework.spots.ZLinkSpotKind.USER.value()) return null;
        Row target = rows.get(ZLinkAuthorityKeyCodec.spot(membership.currentSpotId()));
        if (target == null) return ZLinkFrameworkErrorKind.NOT_FOUND;
        if (target.objectGeneration != membership.currentSpotGeneration()
                || !ownerLeaseIsLive.test(target.owner)
                || participantIsPrepared(ZLinkAuthorityKeyCodec.spot(membership.currentSpotId())))
            return ZLinkFrameworkErrorKind.UNAVAILABLE;
        return new ZLinkServiceAuthorityPayloadCodec()
                        .decode(target.payload)
                        .filter(
                                spot ->
                                        spot.user().isPresent()
                                                && spot.spotId().equals(membership.currentSpotId())
                                                && spot.state()
                                                        == ZLinkServiceAuthorityPayloadCodec.State
                                                                .READY)
                        .isPresent()
                ? null
                : ZLinkFrameworkErrorKind.UNAVAILABLE;
    }

    CompletionStage<Boolean> cleanupDiscarded(
            String key,
            ZLinkAuthoritySnapshot discarded,
            ZLinkLocationOwnerToken currentOwner,
            ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(discarded, "discarded");
        Objects.requireNonNull(currentOwner, "currentOwner");
        if (!currentOwner.ownerId().equals(discarded.ownerId()))
            throw new IllegalArgumentException("Discard cleanup requires the same owner identity");
        return stateLane.runNowOrQueue(
                () -> {
                    if (cancellation.isCancellationRequested())
                        throw new java.util.concurrent.CancellationException();
                    Row current = rows.get(key);
                    if (current == null) return true;
                    if (!discarded.sameIncarnation(snapshot(current, clock.instant()))) return true;
                    return releaseEndedReservationOnLane(key, current, null, currentOwner);
                });
    }

    CompletionStage<Boolean> releaseEndedReservation(
            String key, String expectedStoreVersion, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    Row current = rows.get(key);
                    return completed(
                            current != null
                                    && current.storeVersion.equals(expectedStoreVersion)
                                    && releaseEndedReservationOnLane(key, current));
                });
    }

    private boolean releaseEndedReservationOnLane(String key, Row current) {
        return releaseEndedReservationOnLane(key, current, null);
    }

    CompletionStage<Boolean> releaseEndedReservation(
            ZLinkObjectReservationRequest request,
            String expectedStoreVersion,
            ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    Row current = rows.get(request.authorityKey());
                    return completed(
                            current != null
                                    && current.storeVersion.equals(expectedStoreVersion)
                                    && current.allocation.objectKind() == request.objectKind()
                                    && current.allocation.stableType().equals(request.stableType())
                                    && releaseEndedReservationOnLane(
                                            request.authorityKey(), current, request));
                });
    }

    private boolean releaseEndedReservationOnLane(
            String key, Row current, ZLinkObjectReservationRequest request) {
        return releaseEndedReservationOnLane(key, current, request, null);
    }

    private boolean releaseEndedReservationOnLane(
            String key,
            Row current,
            ZLinkObjectReservationRequest request,
            ZLinkLocationOwnerToken discardedOwner) {
        boolean discarded = discardedOwner != null;
        boolean active = current.allocation.state() == ZLinkPlacementAllocationState.ACTIVE;
        boolean actorClosing =
                ZLinkAuthoritySnapshot.actorClosing(current.payload, current.allocation);
        if ((active && request == null && !discarded && !actorClosing)
                || (!active && discarded)
                || (!active
                        && (current.relocation != null
                                || participantIsPrepared(key)
                                || !Arrays.equals(
                                        current.payload,
                                        ZLinkCanonicalRelocationAuthorityStateCodec
                                                .applicationPayloadOrOriginal(current.payload)))))
            return false;
        boolean ownerLive = ownerLeaseIsLive.test(current.owner);
        boolean authorityOwnerWaiting = false;
        if (active && !ownerLive) {
            boolean steadyReady =
                    !participantIsPrepared(key)
                            && current.relocation == null
                            && ZLinkAuthoritySnapshot.steadyReady(
                                    current.payload, current.allocation);
            authorityOwnerWaiting =
                    (discarded || steadyReady) && ownerLeaseWait.shouldWait(current.owner);
        }
        var descriptor = descriptorLookup.find(current.allocation.descriptor());
        List<String> members = List.of();
        boolean ownerLeaseReleaseBlocked = authorityOwnerWaiting;
        if (active) {
            if (ownerLive && (!discarded || !discardedOwner.equals(current.owner))) return false;
            if (current.relocation != null
                    || participantIsPrepared(key)
                    || !Arrays.equals(
                            current.payload,
                            ZLinkCanonicalRelocationAuthorityStateCodec
                                    .applicationPayloadOrOriginal(current.payload)))
                throw new ZLinkFrameworkException(
                        ZLinkFrameworkErrorKind.UNAVAILABLE,
                        "Ended authority requires relocation recovery");
            if (!discarded && !actorClosing) {
                var target = request.targetDescriptor();
                var targetDescriptor =
                        target.equals(current.allocation.descriptor())
                                ? descriptor
                                : descriptorLookup.find(target);
                ZLinkAuthorityCleanup.requireDisabledCreationPolicy(request, targetDescriptor);
            }
            if (current.allocation.objectKind() != ZLinkPlacementObjectKind.ACTOR) {
                var spot = new ZLinkServiceAuthorityPayloadCodec().decode(current.payload);
                if (spot.isEmpty()
                        || (!discarded
                                && (spot.get().state()
                                                != ZLinkServiceAuthorityPayloadCodec.State.READY
                                        || spot.get().activationRecoveryState().isPresent()))) {
                    throw new ZLinkFrameworkException(
                            ZLinkFrameworkErrorKind.UNAVAILABLE,
                            "Ended Spot authority is not reclaimable");
                }
                if (spot.get().user().isPresent()) {
                    var endedMembers =
                            endedSpotMembers(
                                    key,
                                    current,
                                    spot.get().spotId(),
                                    discarded ? null : request.targetDescriptor());
                    if (discarded && !endedMembers.members().isEmpty()) return false;
                    members = endedMembers.members();
                    ownerLeaseReleaseBlocked |= endedMembers.ownerLeaseReleaseBlocked();
                }
            }
            if (ownerLeaseReleaseBlocked && discarded) return false;
            if (ownerLeaseReleaseBlocked)
                throw new ZLinkFrameworkException(
                        ZLinkFrameworkErrorKind.UNAVAILABLE,
                        "Owner lease is within its authority release wait");
        } else if (ownerLive
                && descriptor != null
                && descriptor.lifecycleGeneration()
                        == current.allocation.descriptorLifecycleGeneration()) return false;
        if (discarded && ownerLive) {
            var result =
                    compareExchangeOnLane(
                            key,
                            new ZLinkAuthorityExpectFound(current.storeVersion),
                            new ZLinkAuthorityDelete(),
                            () -> false);
            return result instanceof ZLinkAuthorityDeleted;
        }
        if (active) adjustActive(current.allocation, current.allocation.capacityBundle(), -1);
        else adjustPending(current.allocation, current.allocation.capacityBundle(), -1);
        var reservation = reservations.remove(key);
        if (reservation != null && !active) reservation.state = State.ABORTED;
        rows.remove(key);
        for (String memberKey : members) {
            Row member = rows.remove(memberKey);
            adjustActive(member.allocation, member.allocation.capacityBundle(), -1);
            reservations.remove(memberKey);
        }
        return true;
    }

    /**
     * Every Actor membership of the old User Spot incarnation must belong to an ended-owner member
     * (location runtime §6.1): steady Ready, activated, outside any aggregate, and with an invalid
     * owner lease. The release must fit one provider batch; the key set mirrors the provider
     * repository batch (authority, owner lease, descriptor and capacity records).
     */
    private record EndedSpotMembers(List<String> members, boolean ownerLeaseReleaseBlocked) {}

    private EndedSpotMembers endedSpotMembers(
            String spotKey, Row spot, String spotId, ZLinkMeshNodeDescriptorKey creationTarget) {
        List<String> members = new ArrayList<>();
        Set<String> batchKeys = new HashSet<>();
        boolean ownerLeaseReleaseBlocked = false;
        batchKeys.add("authority:" + spotKey);
        batchKeys.add("owner:" + spot.owner.ownerId());
        batchKeys.add("descriptor:" + spot.allocation.descriptor());
        if (creationTarget != null) batchKeys.add("descriptor:" + creationTarget);
        batchKeys.add("capacity:" + spot.allocation.descriptor());
        for (var entry : rows.entrySet()) {
            Row row = entry.getValue();
            var actor = new ZLinkActorAuthorityPayloadCodec().decode(row.payload);
            if (actor.isEmpty()
                    || actor.get().currentSpotKind()
                            != systems.zlink.framework.spots.ZLinkSpotKind.USER.value()
                    || !actor.get().currentSpotId().equals(spotId)
                    || actor.get().currentSpotGeneration() != spot.objectGeneration) continue;
            if (creationTarget == null) return new EndedSpotMembers(List.of(entry.getKey()), false);
            if (row.relocation != null
                    || participantIsPrepared(entry.getKey())
                    || !ZLinkAuthoritySnapshot.steadyReady(row.payload, row.allocation))
                throw new ZLinkFrameworkException(
                        ZLinkFrameworkErrorKind.UNAVAILABLE,
                        "User Spot still has a relocating or unactivated member");
            ownerLeaseReleaseBlocked |=
                    ownerLeaseIsLive.test(row.owner) || ownerLeaseWait.shouldWait(row.owner);
            members.add(entry.getKey());
            batchKeys.add("authority:" + entry.getKey());
            batchKeys.add("owner:" + row.owner.ownerId());
            batchKeys.add("capacity:" + row.allocation.descriptor());
        }
        if (batchKeys.size() > ZLinkLocationStoreLimits.MAXIMUM_BATCH_KEYS)
            throw new ZLinkFrameworkException(
                    ZLinkFrameworkErrorKind.UNAVAILABLE,
                    "User Spot member release exceeds one Location Store batch");
        return new EndedSpotMembers(members, ownerLeaseReleaseBlocked);
    }

    public CompletionStage<ZLinkObjectReserveResult> reserve(
            ZLinkObjectReservationRequest request, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    Instant now = clock.instant();
                    Row current = rows.get(request.authorityKey());
                    if (current != null
                            && (current.allocation.objectKind() != request.objectKind()
                                    || !current.allocation
                                            .stableType()
                                            .equals(request.stableType())))
                        return completed(new ZLinkObjectTypeMismatch(snapshot(current, now)));
                    if (current != null
                            && releaseEndedReservationOnLane(
                                    request.authorityKey(), current, request)) current = null;
                    if (current != null) {
                        if (current.allocation.state() == ZLinkPlacementAllocationState.PENDING) {
                            return completed(new ZLinkObjectConflict(snapshot(current, now)));
                        }
                        return completed(new ZLinkObjectAlreadyExists(snapshot(current, now)));
                    }
                    if (!ownerLeaseIsLive.test(request.targetOwner())) {
                        return completed(new ZLinkObjectConflict(new ZLinkAuthorityMissing(now)));
                    }
                    DescriptorAdmission admission =
                            descriptorAdmission(
                                    request.targetDescriptor(),
                                    request.targetDescriptorLifecycleGeneration(),
                                    request.targetOwner(),
                                    request.objectKind(),
                                    request.stableType(),
                                    request.capacityBundle());
                    if (admission == DescriptorAdmission.UNAVAILABLE) {
                        return completed(new ZLinkObjectConflict(new ZLinkAuthorityMissing(now)));
                    }
                    if (admission == DescriptorAdmission.CAPACITY_EXHAUSTED) {
                        return completed(new ZLinkPlacementCapacityExhausted());
                    }
                    if (objectGeneration == Long.MAX_VALUE
                            || authorityOwnerGeneration == Long.MAX_VALUE
                            || revision == Long.MAX_VALUE) {
                        return completed(new ZLinkObjectGenerationExhausted());
                    }
                    long nextGeneration = ++objectGeneration;
                    long nextOwnerGeneration = ++authorityOwnerGeneration;
                    String storeVersion = nextVersion();
                    String reservationVersion = UUID.randomUUID().toString();
                    ZLinkObjectReservation reservation =
                            new ZLinkObjectReservation(
                                    request.authorityKey(),
                                    storeVersion,
                                    nextGeneration,
                                    nextOwnerGeneration,
                                    reservationVersion,
                                    request.targetDescriptor(),
                                    request.targetDescriptorLifecycleGeneration(),
                                    request.targetOwner());
                    rows.put(
                            request.authorityKey(),
                            new Row(
                                    storeVersion,
                                    request.creatingPayload(),
                                    nextGeneration,
                                    nextOwnerGeneration,
                                    request.targetOwner(),
                                    new ZLinkPlacementAllocation(
                                            ZLinkPlacementAllocationState.PENDING,
                                            request.objectKind(),
                                            request.stableType(),
                                            request.targetDescriptor(),
                                            request.targetDescriptorLifecycleGeneration(),
                                            request.capacityBundle())));
                    adjustPending(
                            rows.get(request.authorityKey()).allocation,
                            request.capacityBundle(),
                            1);
                    reservations.put(
                            request.authorityKey(),
                            new ReservationState(reservation, request, State.PREPARED));
                    return completed(new ZLinkObjectReserved(reservation));
                });
    }

    public CompletionStage<ZLinkObjectCommitResult> commit(
            ZLinkObjectReservation reservation,
            byte[] readyPayload,
            ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    return completed(commitLocked(reservation, readyPayload, null));
                });
    }

    public CompletionStage<ZLinkObjectCommitResult> commit(
            ZLinkObjectReservation reservation,
            byte[] readyPayload,
            ZLinkCreationOperationTerminal terminal,
            ZLinkStoreCancellation cancellation) {
        requireTerminal(reservation, terminal, ZLinkCreationTerminalState.CREATED);
        return inStateLane(
                () -> {
                    return completed(commitLocked(reservation, readyPayload, terminal));
                });
    }

    private ZLinkObjectCommitResult commitLocked(
            ZLinkObjectReservation reservation,
            byte[] readyPayload,
            ZLinkCreationOperationTerminal terminal) {
        if (terminal != null && activeTerminal(terminal.operation()) != null) {
            return terminalMatches(terminal)
                    ? ZLinkObjectCommitResult.ALREADY_COMMITTED
                    : ZLinkObjectCommitResult.STALE;
        }
        ReservationState state = reservations.get(reservation.authorityKey());
        if (!sameReservation(state, reservation)) {
            return terminalMatches(terminal)
                    ? ZLinkObjectCommitResult.ALREADY_COMMITTED
                    : ZLinkObjectCommitResult.STALE;
        }
        if (state.state == State.COMMITTED) {
            return terminal == null || terminalMatches(terminal)
                    ? ZLinkObjectCommitResult.ALREADY_COMMITTED
                    : ZLinkObjectCommitResult.STALE;
        }
        if (state.state == State.ABORTED) {
            return ZLinkObjectCommitResult.STALE;
        }
        if (!ownerLeaseIsLive.test(reservation.targetOwner())) {
            return ZLinkObjectCommitResult.STALE;
        }
        Row current = rows.get(reservation.authorityKey());
        if (!pendingReservationMatches(current, state.reservation)) {
            return ZLinkObjectCommitResult.STALE;
        }
        if (!descriptorIsCurrent(
                reservation.targetDescriptor(),
                current.allocation.objectKind(),
                current.allocation.stableType())) {
            return ZLinkObjectCommitResult.STALE;
        }
        if (spotMembershipFailure(current.payload, readyPayload, null) != null)
            return ZLinkObjectCommitResult.STALE;
        if (!hasCounterRoom(revision, 1)) {
            return ZLinkObjectCommitResult.GENERATION_EXHAUSTED;
        }
        rows.put(
                reservation.authorityKey(),
                current.withPayloadAndAllocation(
                        nextVersion(),
                        readyPayload,
                        withAllocationState(
                                current.allocation, ZLinkPlacementAllocationState.ACTIVE)));
        activateAllocation(current.allocation);
        state.state = State.COMMITTED;
        if (terminal != null) {
            creationTerminals.put(terminal.operation(), terminal);
        }
        return ZLinkObjectCommitResult.COMMITTED;
    }

    public CompletionStage<ZLinkObjectRejectResult> reject(
            ZLinkObjectReservation reservation,
            ZLinkCreationOperationTerminal terminal,
            ZLinkStoreCancellation cancellation) {
        requireTerminal(reservation, terminal, ZLinkCreationTerminalState.REJECTED);
        return inStateLane(
                () -> {
                    if (activeTerminal(terminal.operation()) != null) {
                        return completed(
                                terminalMatches(terminal)
                                        ? ZLinkObjectRejectResult.ALREADY_REJECTED
                                        : ZLinkObjectRejectResult.STALE);
                    }
                    ReservationState state = reservations.get(reservation.authorityKey());
                    if (!sameReservation(state, reservation)) {
                        return completed(
                                terminalMatches(terminal)
                                        ? ZLinkObjectRejectResult.ALREADY_REJECTED
                                        : ZLinkObjectRejectResult.STALE);
                    }
                    if (state.state != State.PREPARED) {
                        return completed(ZLinkObjectRejectResult.STALE);
                    }
                    Row current = rows.get(reservation.authorityKey());
                    if (!pendingReservationMatches(current, state.reservation)) {
                        return completed(ZLinkObjectRejectResult.STALE);
                    }
                    if (!hasCounterRoom(revision, 1)) {
                        return completed(ZLinkObjectRejectResult.GENERATION_EXHAUSTED);
                    }
                    rows.remove(reservation.authorityKey());
                    adjustPending(current.allocation, current.allocation.capacityBundle(), -1);
                    state.state = State.ABORTED;
                    revision++;
                    creationTerminals.put(terminal.operation(), terminal);
                    return completed(ZLinkObjectRejectResult.REJECTED);
                });
    }

    public CompletionStage<ZLinkObjectAbortResult> abort(
            ZLinkObjectReservation reservation, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    ReservationState state = reservations.get(reservation.authorityKey());
                    if (!sameReservation(state, reservation)) {
                        return completed(ZLinkObjectAbortResult.STALE);
                    }
                    if (state.state == State.ABORTED) {
                        return completed(ZLinkObjectAbortResult.ALREADY_ABORTED);
                    }
                    if (state.state == State.COMMITTED) {
                        return completed(ZLinkObjectAbortResult.STALE);
                    }
                    Row current = rows.get(reservation.authorityKey());
                    if (!pendingReservationMatches(current, state.reservation)) {
                        return completed(ZLinkObjectAbortResult.STALE);
                    }
                    rows.remove(reservation.authorityKey());
                    adjustPending(current.allocation, current.allocation.capacityBundle(), -1);
                    state.state = State.ABORTED;
                    return completed(ZLinkObjectAbortResult.ABORTED);
                });
    }

    public CompletionStage<ZLinkObjectAbortResult> abort(
            ZLinkObjectReservation reservation,
            ZLinkCreationOperationTerminal terminal,
            ZLinkStoreCancellation cancellation) {
        requireTerminal(reservation, terminal, ZLinkCreationTerminalState.FAILED);
        return inStateLane(
                () -> {
                    if (activeTerminal(terminal.operation()) != null) {
                        return completed(
                                terminalMatches(terminal)
                                        ? ZLinkObjectAbortResult.ALREADY_ABORTED
                                        : ZLinkObjectAbortResult.STALE);
                    }
                    ReservationState state = reservations.get(reservation.authorityKey());
                    if (!sameReservation(state, reservation)) {
                        return completed(
                                terminalMatches(terminal)
                                        ? ZLinkObjectAbortResult.ALREADY_ABORTED
                                        : ZLinkObjectAbortResult.STALE);
                    }
                    if (state.state == State.ABORTED) {
                        return completed(ZLinkObjectAbortResult.ALREADY_ABORTED);
                    }
                    if (state.state == State.COMMITTED) {
                        return completed(ZLinkObjectAbortResult.STALE);
                    }
                    Row current = rows.get(reservation.authorityKey());
                    if (!pendingReservationMatches(current, state.reservation)) {
                        return completed(ZLinkObjectAbortResult.STALE);
                    }
                    rows.remove(reservation.authorityKey());
                    adjustPending(current.allocation, current.allocation.capacityBundle(), -1);
                    state.state = State.ABORTED;
                    creationTerminals.put(terminal.operation(), terminal);
                    return completed(ZLinkObjectAbortResult.ABORTED);
                });
    }

    public CompletionStage<ZLinkCreationTerminalReadResult> readCreationTerminal(
            ZLinkCreationOperationIdentity operation, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    ZLinkCreationOperationTerminal terminal = activeTerminal(operation);
                    if (terminal == null) {
                        return completed(new ZLinkCreationTerminalMissing());
                    }
                    return completed(new ZLinkCreationTerminalFound(terminal.terminalEnvelope()));
                });
    }

    private boolean terminalMatches(ZLinkCreationOperationTerminal terminal) {
        if (terminal == null) {
            return false;
        }
        ZLinkCreationOperationTerminal stored = activeTerminal(terminal.operation());
        return stored != null
                && stored.operation().equals(terminal.operation())
                && stored.reservation().equals(terminal.reservation())
                && stored.state() == terminal.state()
                && Arrays.equals(stored.terminalEnvelope(), terminal.terminalEnvelope())
                && stored.expiresAt().equals(terminal.expiresAt());
    }

    private ZLinkCreationOperationTerminal activeTerminal(
            ZLinkCreationOperationIdentity operation) {
        ZLinkCreationOperationTerminal terminal = creationTerminals.get(operation);
        if (terminal != null && !terminal.expiresAt().isAfter(clock.instant())) {
            creationTerminals.remove(operation);
            return null;
        }
        return terminal;
    }

    private void requireTerminal(
            ZLinkObjectReservation reservation,
            ZLinkCreationOperationTerminal terminal,
            ZLinkCreationTerminalState expectedState) {
        Objects.requireNonNull(terminal, "terminal");
        if (!reservation.equals(terminal.reservation())) {
            throw new IllegalArgumentException(
                    "terminal reservation must match the exact reservation");
        }
        if (terminal.state() != expectedState) {
            throw new IllegalArgumentException("terminal state must be " + expectedState);
        }
        if (!terminal.expiresAt().isAfter(clock.instant())) {
            throw new IllegalArgumentException(
                    "terminal expiresAt must be later than provider store time");
        }
    }

    private static boolean isEmptyMembership(byte[] membership) {
        return membership.length == 0 || Arrays.equals(membership, new byte[] {'[', ']'});
    }

    public CompletionStage<ZLinkAggregatePrepareResult> prepareAggregate(
            ZLinkAggregatePrepareRequest request, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    AggregateState existing = aggregates.get(request.aggregateId());
                    ZLinkAggregateFence fence =
                            new ZLinkAggregateFence(
                                    request.aggregateId(), request.aggregateGeneration());
                    if (existing != null) {
                        if (exactAggregateRequest(existing.request, request)) {
                            return completed(new ZLinkAggregateAlreadyPrepared(fence));
                        }
                        boolean nextCommittedGeneration =
                                existing.state == State.COMMITTED
                                        && existing.request.aggregateGeneration() != Long.MAX_VALUE
                                        && request.aggregateGeneration()
                                                == existing.request.aggregateGeneration() + 1;
                        if (!nextCommittedGeneration) {
                            return completed(
                                    existing.request.aggregateGeneration()
                                                    == request.aggregateGeneration()
                                            ? new ZLinkAggregateConflict()
                                            : new ZLinkAggregateStale());
                        }
                    }
                    if (!ownerLeaseIsLive.test(request.targetOwner())) {
                        return completed(new ZLinkAggregateConflict());
                    }
                    int ownerGenerationCount =
                            Math.toIntExact(
                                    request.participants().stream()
                                            .filter(
                                                    participant ->
                                                            participant.ownerTransition()
                                                                    == ZLinkAuthorityGenerationTransition
                                                                            .NEW_OWNER)
                                            .count());
                    if (ownerGenerationCount == 0
                            && request.participants().stream()
                                    .anyMatch(
                                            participant ->
                                                    !isEmptyMembership(
                                                            participant.membershipMutation()))) {
                        return completed(new ZLinkAggregateConflict());
                    }
                    if (!hasCounterRoom(authorityOwnerGeneration, ownerGenerationCount)
                            || !hasCounterRoom(revision, request.participants().size())) {
                        return completed(new ZLinkAggregateGenerationExhausted());
                    }
                    for (ZLinkAggregateParticipant participant : request.participants()) {
                        Row row = rows.get(participant.authorityKey());
                        if (row == null
                                || participantIsPrepared(participant.authorityKey())
                                || row.allocation.state() != ZLinkPlacementAllocationState.ACTIVE
                                || !row.storeVersion.equals(participant.casStoreVersion())
                                || (participant.ownerTransition()
                                                == ZLinkAuthorityGenerationTransition.NEW_OWNER
                                        && !targetSupportsAllocation(request, row.allocation))) {
                            return completed(new ZLinkAggregateConflict());
                        }
                    }
                    if (!aggregateBundleMatchesParticipants(request)
                            || descriptorAdmission(
                                            request.targetDescriptor(),
                                            request.targetDescriptorLifecycleGeneration(),
                                            request.targetOwner(),
                                            request.capacityBundle())
                                    != DescriptorAdmission.ACCEPTED) {
                        return completed(new ZLinkAggregateConflict());
                    }
                    adjustPending(aggregateTargetAllocation(request), request.capacityBundle(), 1);
                    aggregates.put(
                            request.aggregateId(), new AggregateState(request, State.PREPARED));
                    return completed(new ZLinkAggregatePrepared(fence));
                });
    }

    private boolean participantIsPrepared(String authorityKey) {
        return aggregates.values().stream()
                .anyMatch(
                        aggregate ->
                                aggregate.state == State.PREPARED
                                        && aggregate.request.participants().stream()
                                                .anyMatch(
                                                        participant ->
                                                                participant
                                                                        .authorityKey()
                                                                        .equals(authorityKey)));
    }

    public CompletionStage<ZLinkAggregateCommitResult> commitAggregate(
            ZLinkAggregateFence fence, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    AggregateState state = aggregates.get(fence.aggregateId());
                    if (!sameAggregate(state, fence)) {
                        return completed(ZLinkAggregateCommitResult.STALE);
                    }
                    if (state.state == State.COMMITTED) {
                        return completed(ZLinkAggregateCommitResult.ALREADY_COMMITTED);
                    }
                    if (state.state != State.PREPARED) {
                        return completed(ZLinkAggregateCommitResult.STALE);
                    }
                    if (!ownerLeaseIsLive.test(state.request.targetOwner())) {
                        return completed(ZLinkAggregateCommitResult.STALE);
                    }
                    if (!aggregateStateIsCurrent(state.request, fence)) {
                        return completed(ZLinkAggregateCommitResult.STALE);
                    }
                    for (var participant : state.request.participants()) {
                        var actor =
                                new ZLinkActorAuthorityPayloadCodec()
                                        .decode(participant.authorityPayload());
                        if (actor.isPresent()) {
                            var target =
                                    state.request.participants().stream()
                                            .filter(
                                                    spot ->
                                                            spot.authorityKey()
                                                                    .equals(
                                                                            ZLinkAuthorityKeyCodec
                                                                                    .spot(
                                                                                            actor.get()
                                                                                                    .currentSpotId())))
                                            .findFirst();
                            if (target.isPresent()) {
                                if (target.get().objectGeneration()
                                                != actor.get().currentSpotGeneration()
                                        || new ZLinkServiceAuthorityPayloadCodec()
                                                .decode(target.get().authorityPayload())
                                                .filter(
                                                        spot ->
                                                                spot.user().isPresent()
                                                                        && spot.spotId()
                                                                                .equals(
                                                                                        actor.get()
                                                                                                .currentSpotId()))
                                                .isEmpty())
                                    return completed(ZLinkAggregateCommitResult.STALE);
                                continue;
                            }
                        }
                        if (spotMembershipFailure(
                                        rows.get(participant.authorityKey()).payload,
                                        participant.authorityPayload(),
                                        state)
                                != null) return completed(ZLinkAggregateCommitResult.STALE);
                    }
                    int ownerGenerationCount =
                            Math.toIntExact(
                                    state.request.participants().stream()
                                            .filter(
                                                    participant ->
                                                            participant.ownerTransition()
                                                                    == ZLinkAuthorityGenerationTransition
                                                                            .NEW_OWNER)
                                            .count());
                    if (!hasCounterRoom(authorityOwnerGeneration, ownerGenerationCount)
                            || !hasCounterRoom(revision, state.request.participants().size())) {
                        return completed(ZLinkAggregateCommitResult.GENERATION_EXHAUSTED);
                    }
                    for (ZLinkAggregateParticipant participant : state.request.participants()) {
                        Row current = rows.get(participant.authorityKey());
                        boolean changesOwner =
                                participant.ownerTransition()
                                        == ZLinkAuthorityGenerationTransition.NEW_OWNER;
                        long ownerGeneration =
                                changesOwner
                                        ? ++authorityOwnerGeneration
                                        : current.authorityOwnerGeneration;
                        ZLinkPlacementAllocation targetAllocation =
                                changesOwner
                                        ? aggregateTargetAllocation(
                                                state.request, current.allocation)
                                        : current.allocation;
                        rows.put(
                                participant.authorityKey(),
                                new Row(
                                        nextVersion(),
                                        participant.authorityPayload(),
                                        current.objectGeneration,
                                        ownerGeneration,
                                        changesOwner ? state.request.targetOwner() : current.owner,
                                        targetAllocation,
                                        participant.relocation() == null
                                                ? current.relocation
                                                : participant.relocation().phase("committed")));
                        membershipMutations.put(
                                participant.authorityKey(), participant.membershipMutation());
                        if (changesOwner) {
                            adjustActive(
                                    current.allocation, current.allocation.capacityBundle(), -1);
                        }
                    }
                    adjustPending(
                            aggregateTargetAllocation(state.request),
                            state.request.capacityBundle(),
                            -1);
                    adjustActive(
                            aggregateTargetAllocation(state.request),
                            state.request.capacityBundle(),
                            1);
                    state.state = State.COMMITTED;
                    state.storeVersion = nextVersion();
                    return completed(ZLinkAggregateCommitResult.COMMITTED);
                });
    }

    public CompletionStage<ZLinkAggregateAbortResult> abortAggregate(
            ZLinkAggregateFence fence, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    AggregateState state = aggregates.get(fence.aggregateId());
                    if (!sameAggregate(state, fence)) {
                        return completed(ZLinkAggregateAbortResult.STALE);
                    }
                    if (state.state == State.ABORTED) {
                        return completed(ZLinkAggregateAbortResult.ALREADY_ABORTED);
                    }
                    if (state.state == State.COMMITTED) {
                        return completed(ZLinkAggregateAbortResult.STALE);
                    }
                    state.state = State.ABORTED;
                    adjustPending(
                            aggregateTargetAllocation(state.request),
                            state.request.capacityBundle(),
                            -1);
                    return completed(ZLinkAggregateAbortResult.ABORTED);
                });
    }

    public CompletionStage<Optional<ZLinkAggregateProgressSnapshot>> readAggregateProgress(
            ZLinkAggregateFence fence, ZLinkStoreCancellation cancellation) {
        return inStateLane(
                () -> {
                    AggregateState state = aggregates.get(fence.aggregateId());
                    if (!sameAggregate(state, fence) || state.state != State.COMMITTED) {
                        return completed(Optional.empty());
                    }
                    return completed(Optional.of(progressSnapshot(state, fence)));
                });
    }

    public CompletionStage<Boolean> removeAggregateProgress(
            ZLinkAggregateFence fence,
            String expectedStoreVersion,
            ZLinkStoreCancellation cancellation) {
        Objects.requireNonNull(expectedStoreVersion, "expectedStoreVersion");
        return inStateLane(
                () -> {
                    AggregateState state = aggregates.get(fence.aggregateId());
                    if (!sameAggregate(state, fence)
                            || state.state != State.COMMITTED
                            || !expectedStoreVersion.equals(state.storeVersion)
                            || !ownerLeaseIsLive.test(state.request.targetOwner())) {
                        return completed(false);
                    }
                    aggregates.remove(fence.aggregateId());
                    return completed(true);
                });
    }

    private static ZLinkAggregateProgressSnapshot progressSnapshot(
            AggregateState state, ZLinkAggregateFence fence) {
        return new ZLinkAggregateProgressSnapshot(fence, state.storeVersion, state.request);
    }

    private boolean matches(Row current, ZLinkAuthorityExpectation expectation) {
        return current != null
                && current.storeVersion.equals(
                        ((ZLinkAuthorityExpectFound) expectation).storeVersion());
    }

    private String nextVersion() {
        if (revision == Long.MAX_VALUE) {
            throw new ZLinkConfigurationException("authority Store revision is exhausted");
        }
        return Long.toString(++revision);
    }

    private static boolean sameReservation(
            ReservationState state, ZLinkObjectReservation reservation) {
        return state != null && state.reservation.equals(reservation);
    }

    private DescriptorAdmission descriptorAdmission(
            ZLinkMeshNodeDescriptorKey descriptorKey,
            long lifecycleGeneration,
            ZLinkLocationOwnerToken owner,
            ZLinkPlacementObjectKind objectKind,
            String stableType,
            ZLinkPlacementCapacityBundle capacityBundle) {
        ZLinkMeshNodeDescriptor descriptor =
                descriptorForOwner(descriptorKey, lifecycleGeneration, owner);
        if (descriptor == null
                || !descriptor.meshName().equals(descriptorKey.meshName())
                || !descriptor.rid().equals(descriptorKey.rid())
                || descriptor.state()
                        != systems.zlink.framework.runtime.host.ZLinkFrameworkRuntimeState.SERVING
                || descriptor.objectRole() != ZLinkMeshNodeObjectRole.SERVER
                || descriptor.placementWeight() <= 0) {
            return DescriptorAdmission.UNAVAILABLE;
        }
        ZLinkObjectCapability capability =
                descriptor.objectCapabilities().stream()
                        .filter(
                                candidate ->
                                        candidate.objectKind() == objectKind
                                                && candidate.stableType().equals(stableType))
                        .findFirst()
                        .orElse(null);
        if (capability == null) {
            return DescriptorAdmission.UNAVAILABLE;
        }
        if (!bundleMatchesObject(capacityBundle, objectKind, stableType)) {
            return DescriptorAdmission.UNAVAILABLE;
        }
        return canReserve(descriptorKey, descriptor, capacityBundle)
                ? DescriptorAdmission.ACCEPTED
                : DescriptorAdmission.CAPACITY_EXHAUSTED;
    }

    private boolean descriptorIsCurrent(
            ZLinkMeshNodeDescriptorKey descriptorKey,
            ZLinkPlacementObjectKind objectKind,
            String stableType) {
        ZLinkMeshNodeDescriptor descriptor = descriptorLookup.find(descriptorKey);
        return descriptor != null
                && descriptor.objectRole() == ZLinkMeshNodeObjectRole.SERVER
                && descriptor.objectCapabilities().stream()
                        .anyMatch(
                                capability ->
                                        capability.objectKind() == objectKind
                                                && capability.stableType().equals(stableType));
    }

    private DescriptorAdmission descriptorAdmission(
            ZLinkMeshNodeDescriptorKey descriptorKey,
            long lifecycleGeneration,
            ZLinkLocationOwnerToken owner,
            ZLinkPlacementCapacityBundle capacityBundle) {
        ZLinkMeshNodeDescriptor descriptor =
                descriptorForOwner(descriptorKey, lifecycleGeneration, owner);
        if (descriptor == null
                || descriptor.state()
                        != systems.zlink.framework.runtime.host.ZLinkFrameworkRuntimeState.SERVING
                || descriptor.objectRole() != ZLinkMeshNodeObjectRole.SERVER
                || descriptor.placementWeight() <= 0) {
            return DescriptorAdmission.UNAVAILABLE;
        }
        if (capacityBundle.spotType().isPresent()) {
            ZLinkSpotTypeCapacityDelta spot = capacityBundle.spotType().orElseThrow();
            boolean supported =
                    descriptor.objectCapabilities().stream()
                            .anyMatch(
                                    capability ->
                                            capability.objectKind() == spot.objectKind()
                                                    && capability
                                                            .stableType()
                                                            .equals(spot.stableType()));
            if (!supported) {
                return DescriptorAdmission.UNAVAILABLE;
            }
        }
        return canReserve(descriptorKey, descriptor, capacityBundle)
                ? DescriptorAdmission.ACCEPTED
                : DescriptorAdmission.CAPACITY_EXHAUSTED;
    }

    private boolean canReserve(
            ZLinkMeshNodeDescriptorKey descriptorKey,
            ZLinkMeshNodeDescriptor descriptor,
            ZLinkPlacementCapacityBundle bundle) {
        var counters = allocationCounters.get(descriptorKey);
        if (!hasCapacity(
                        counters == null ? null : counters.actors,
                        descriptor.capacity().actors().limit(),
                        bundle.actorSlots())
                || !hasCapacity(
                        counters == null ? null : counters.spots,
                        descriptor.capacity().spots().limit(),
                        bundle.spotSlots())) {
            return false;
        }
        var spotType = bundle.spotType().orElse(null);
        if (spotType == null) {
            return true;
        }
        var capability =
                descriptor.objectCapabilities().stream()
                        .filter(
                                candidate ->
                                        candidate.objectKind() == spotType.objectKind()
                                                && candidate
                                                        .stableType()
                                                        .equals(spotType.stableType()))
                        .findFirst()
                        .orElse(null);
        var typeCounter =
                counters == null
                        ? null
                        : counters.spotTypes.get(
                                new SpotType(spotType.objectKind(), spotType.stableType()));
        return capability != null
                && hasCapacity(typeCounter, capability.spotLimit(), spotType.slots());
    }

    private static boolean hasCapacity(CapacityCounter counter, int limit, int requested) {
        if (limit == 0 || requested == 0) {
            return true;
        }
        long remaining = (long) limit - requested;
        return counter == null
                ? remaining >= 0
                : counter.active <= remaining && counter.pending <= remaining - counter.active;
    }

    private static boolean bundleMatchesObject(
            ZLinkPlacementCapacityBundle bundle, ZLinkPlacementObjectKind kind, String stableType) {
        if (kind == ZLinkPlacementObjectKind.ACTOR) {
            return bundle.actorSlots() > 0
                    && bundle.spotSlots() == 0
                    && bundle.spotType().isEmpty();
        }
        return bundle.actorSlots() == 0
                && bundle.spotSlots() > 0
                && bundle.spotType()
                        .filter(
                                delta ->
                                        delta.objectKind() == kind
                                                && delta.stableType().equals(stableType)
                                                && delta.slots() == bundle.spotSlots())
                        .isPresent();
    }

    private static ZLinkPlacementAllocation aggregateTargetAllocation(
            ZLinkAggregatePrepareRequest request) {
        ZLinkSpotTypeCapacityDelta spotType = request.capacityBundle().spotType().orElse(null);
        return new ZLinkPlacementAllocation(
                ZLinkPlacementAllocationState.ACTIVE,
                spotType == null ? ZLinkPlacementObjectKind.ACTOR : spotType.objectKind(),
                spotType == null ? "aggregate-actors" : spotType.stableType(),
                request.targetDescriptor(),
                request.targetDescriptorLifecycleGeneration(),
                request.capacityBundle());
    }

    private static ZLinkPlacementAllocation aggregateTargetAllocation(
            ZLinkAggregatePrepareRequest request, ZLinkPlacementAllocation source) {
        return new ZLinkPlacementAllocation(
                ZLinkPlacementAllocationState.ACTIVE,
                source.objectKind(),
                source.stableType(),
                request.targetDescriptor(),
                request.targetDescriptorLifecycleGeneration(),
                source.capacityBundle());
    }

    private ZLinkMeshNodeDescriptor descriptorForOwner(
            ZLinkMeshNodeDescriptorKey key,
            long lifecycleGeneration,
            ZLinkLocationOwnerToken owner) {
        var descriptor = descriptorLookup.find(key);
        return descriptor != null
                        && descriptor.lifecycleGeneration() == lifecycleGeneration
                        && descriptor.ownerId().equals(owner.ownerId())
                        && descriptor.leaseGeneration() == owner.leaseGeneration()
                ? descriptor
                : null;
    }

    private boolean targetSupportsAllocation(
            ZLinkAggregatePrepareRequest request, ZLinkPlacementAllocation allocation) {
        ZLinkMeshNodeDescriptor descriptor =
                descriptorForOwner(
                        request.targetDescriptor(),
                        request.targetDescriptorLifecycleGeneration(),
                        request.targetOwner());
        return descriptor != null
                && descriptor.objectCapabilities().stream()
                        .anyMatch(
                                capability ->
                                        capability.objectKind() == allocation.objectKind()
                                                && capability
                                                        .stableType()
                                                        .equals(allocation.stableType()));
    }

    private boolean aggregateBundleMatchesParticipants(ZLinkAggregatePrepareRequest request) {
        long actors = 0;
        long spots = 0;
        ZLinkSpotTypeCapacityDelta expectedSpotType = null;
        for (ZLinkAggregateParticipant participant : request.participants()) {
            if (participant.ownerTransition() != ZLinkAuthorityGenerationTransition.NEW_OWNER) {
                continue;
            }
            Row row = rows.get(participant.authorityKey());
            if (row == null) {
                return false;
            }
            ZLinkPlacementCapacityBundle bundle = row.allocation.capacityBundle();
            actors = Math.addExact(actors, bundle.actorSlots());
            spots = Math.addExact(spots, bundle.spotSlots());
            if (bundle.spotType().isPresent()) {
                ZLinkSpotTypeCapacityDelta current = bundle.spotType().orElseThrow();
                if (expectedSpotType != null
                        && (expectedSpotType.objectKind() != current.objectKind()
                                || !expectedSpotType.stableType().equals(current.stableType()))) {
                    return false;
                }
                expectedSpotType = current;
            }
        }
        ZLinkPlacementCapacityBundle requested = request.capacityBundle();
        return actors == requested.actorSlots()
                && spots == requested.spotSlots()
                && Objects.equals(expectedSpotType, requested.spotType().orElse(null));
    }

    private static boolean pendingReservationMatches(Row row, ZLinkObjectReservation reservation) {
        return row != null
                && row.storeVersion.equals(reservation.storeVersion())
                && row.objectGeneration == reservation.objectGeneration()
                && row.authorityOwnerGeneration == reservation.authorityOwnerGeneration()
                && row.owner.equals(reservation.targetOwner())
                && row.allocation.state() == ZLinkPlacementAllocationState.PENDING
                && row.allocation.descriptor().equals(reservation.targetDescriptor())
                && row.allocation.descriptorLifecycleGeneration()
                        == reservation.targetDescriptorLifecycleGeneration();
    }

    private static ZLinkPlacementAllocation withAllocationState(
            ZLinkPlacementAllocation allocation, ZLinkPlacementAllocationState state) {
        return new ZLinkPlacementAllocation(
                state,
                allocation.objectKind(),
                allocation.stableType(),
                allocation.descriptor(),
                allocation.descriptorLifecycleGeneration(),
                allocation.capacityBundle());
    }

    private void activateAllocation(ZLinkPlacementAllocation allocation) {
        adjustPending(allocation, allocation.capacityBundle(), -1);
        adjustActive(allocation, allocation.capacityBundle(), 1);
    }

    private void adjustPending(
            ZLinkPlacementAllocation allocation,
            ZLinkPlacementCapacityBundle bundle,
            int direction) {
        adjustBundle(allocation, bundle, direction, false);
    }

    private void adjustActive(
            ZLinkPlacementAllocation allocation,
            ZLinkPlacementCapacityBundle bundle,
            int direction) {
        adjustBundle(allocation, bundle, direction, true);
    }

    private void adjustBundle(
            ZLinkPlacementAllocation allocation,
            ZLinkPlacementCapacityBundle bundle,
            int direction,
            boolean active) {
        var descriptor = allocation.descriptor();
        var counters =
                direction > 0
                        ? allocationCounters.computeIfAbsent(
                                descriptor, ignored -> new CapacityCounters())
                        : allocationCounters.get(descriptor);
        if (counters == null) {
            throw new IllegalStateException("placement capacity record is missing");
        }
        var delta = bundle.spotType().orElse(null);
        CapacityCounter type = null;
        if (delta != null) {
            var key = new SpotType(delta.objectKind(), delta.stableType());
            type =
                    direction > 0
                            ? counters.spotTypes.computeIfAbsent(
                                    key, ignored -> new CapacityCounter())
                            : counters.spotTypes.get(key);
            if (type == null) {
                throw new IllegalStateException("Spot type capacity counter is missing");
            }
        }
        long actors = counters.actors.adjustedValue((long) direction * bundle.actorSlots(), active);
        long spots = counters.spots.adjustedValue((long) direction * bundle.spotSlots(), active);
        long spotType =
                type == null ? 0 : type.adjustedValue((long) direction * delta.slots(), active);
        counters.actors.set(actors, active);
        counters.spots.set(spots, active);
        if (type != null) {
            type.set(spotType, active);
        }
    }

    long activeCapacity(ZLinkMeshNodeDescriptorKey descriptor) {
        return inStateLane(
                () -> {
                    var counters = allocationCounters.get(descriptor);
                    return counters == null ? 0 : counters.actors.active + counters.spots.active;
                });
    }

    long pendingCapacity(ZLinkMeshNodeDescriptorKey descriptor) {
        return inStateLane(
                () -> {
                    var counters = allocationCounters.get(descriptor);
                    return counters == null ? 0 : counters.actors.pending + counters.spots.pending;
                });
    }

    long[] kindCapacity(ZLinkMeshNodeDescriptorKey descriptor, boolean actors) {
        return inStateLane(
                () -> {
                    var counters = allocationCounters.get(descriptor);
                    var counter =
                            counters == null ? null : (actors ? counters.actors : counters.spots);
                    return capacityUsage(counter);
                });
    }

    long[] typeCapacity(
            ZLinkMeshNodeDescriptorKey descriptor,
            ZLinkPlacementObjectKind kind,
            String stableType) {
        return inStateLane(
                () -> {
                    var counters = allocationCounters.get(descriptor);
                    return capacityUsage(
                            counters == null
                                    ? null
                                    : counters.spotTypes.get(new SpotType(kind, stableType)));
                });
    }

    private static long[] capacityUsage(CapacityCounter counter) {
        return counter == null ? new long[] {0, 0} : new long[] {counter.active, counter.pending};
    }

    byte[] membershipMutation(String authorityKey) {
        return inStateLane(() -> membershipMutationOnLane(authorityKey));
    }

    private byte[] membershipMutationOnLane(String authorityKey) {
        byte[] value = membershipMutations.get(authorityKey);
        return value == null ? null : value.clone();
    }

    private static boolean exactAggregateRequest(
            ZLinkAggregatePrepareRequest left, ZLinkAggregatePrepareRequest right) {
        if (!left.aggregateId().equals(right.aggregateId())
                || left.aggregateGeneration() != right.aggregateGeneration()
                || !left.targetOwner().equals(right.targetOwner())
                || !left.targetDescriptor().equals(right.targetDescriptor())
                || left.targetDescriptorLifecycleGeneration()
                        != right.targetDescriptorLifecycleGeneration()
                || !left.capacityBundle().equals(right.capacityBundle())
                || !Arrays.equals(left.inventoryDigest(), right.inventoryDigest())
                || left.participants().size() != right.participants().size()) {
            return false;
        }
        for (int index = 0; index < left.participants().size(); index++) {
            ZLinkAggregateParticipant first = left.participants().get(index);
            ZLinkAggregateParticipant second = right.participants().get(index);
            if (!first.authorityKey().equals(second.authorityKey())
                    || !first.expectedStoreVersion().equals(second.expectedStoreVersion())
                    || first.ownerTransition() != second.ownerTransition()
                    || !Arrays.equals(first.authorityPayload(), second.authorityPayload())
                    || !Arrays.equals(first.membershipMutation(), second.membershipMutation())) {
                return false;
            }
        }
        return true;
    }

    private static boolean hasCounterRoom(long current, int increments) {
        return increments >= 0 && current <= Long.MAX_VALUE - increments;
    }

    private boolean aggregateStateIsCurrent(
            ZLinkAggregatePrepareRequest request, ZLinkAggregateFence aggregateFence) {
        ZLinkMeshNodeDescriptor target = descriptorLookup.find(request.targetDescriptor());
        if (target == null
                || target.state()
                        != systems.zlink.framework.runtime.host.ZLinkFrameworkRuntimeState.SERVING
                || target.objectRole() != ZLinkMeshNodeObjectRole.SERVER
                || target.placementWeight() <= 0) {
            return false;
        }
        for (ZLinkAggregateParticipant participant : request.participants()) {
            Row current = rows.get(participant.authorityKey());
            if (current == null || !current.storeVersion.equals(participant.casStoreVersion())) {
                return false;
            }
            if (participant.ownerTransition() != ZLinkAuthorityGenerationTransition.NEW_OWNER) {
                continue;
            }
            if (!targetSupportsAllocation(request, current.allocation)) {
                return false;
            }
        }
        return true;
    }

    private static boolean sameAggregate(AggregateState state, ZLinkAggregateFence fence) {
        return state != null && state.request.aggregateGeneration() == fence.aggregateGeneration();
    }

    private ZLinkAuthoritySnapshot snapshot(Row row, Instant now) {
        Optional<ZLinkPendingObjectCreation> pending = Optional.empty();
        if (row.allocation.state() == ZLinkPlacementAllocationState.PENDING) {
            ReservationState state =
                    reservations.values().stream()
                            .filter(
                                    value ->
                                            value.state == State.PREPARED
                                                    && pendingReservationMatches(
                                                            row, value.reservation))
                            .findFirst()
                            .orElse(null);
            if (state != null) {
                pending =
                        Optional.of(
                                new ZLinkPendingObjectCreation(
                                        state.reservation.reservationVersion(),
                                        state.request.creationIntentReference(),
                                        state.request.creationIntentHash(),
                                        state.request.creationIntentEncodedSize()));
            }
        }
        return new ZLinkAuthoritySnapshot(
                row.storeVersion,
                row.payload,
                row.objectGeneration,
                row.authorityOwnerGeneration,
                row.owner.ownerId(),
                row.owner.leaseGeneration(),
                row.allocation,
                pending,
                now,
                row.relocation,
                0);
    }

    private static ZLinkAuthorityStored stored(Row row, Instant now) {
        return new ZLinkAuthorityStored(
                row.storeVersion,
                row.payload,
                row.objectGeneration,
                row.authorityOwnerGeneration,
                row.owner.ownerId(),
                row.owner.leaseGeneration(),
                row.allocation,
                now);
    }

    private static <T> CompletionStage<T> completed(T value) {
        return CompletableFuture.completedFuture(value);
    }

    private <T> T inStateLane(Supplier<T> work) {
        if (stateLane.isOnLane()) {
            return work.get();
        }
        return stateLane.awaitResult(work);
    }

    private record Row(
            String storeVersion,
            byte[] payload,
            long objectGeneration,
            long authorityOwnerGeneration,
            ZLinkLocationOwnerToken owner,
            ZLinkPlacementAllocation allocation,
            ZLinkAuthorityRelocation relocation) {
        private Row(
                String storeVersion,
                byte[] payload,
                long objectGeneration,
                long authorityOwnerGeneration,
                ZLinkLocationOwnerToken owner,
                ZLinkPlacementAllocation allocation) {
            this(
                    storeVersion,
                    payload,
                    objectGeneration,
                    authorityOwnerGeneration,
                    owner,
                    allocation,
                    null);
        }

        private Row {
            payload = payload.clone();
        }

        private Row withPayloadAndAllocation(
                String version, byte[] value, ZLinkPlacementAllocation nextAllocation) {
            return new Row(
                    version,
                    value,
                    objectGeneration,
                    authorityOwnerGeneration,
                    owner,
                    nextAllocation,
                    relocation);
        }
    }

    private record SpotType(ZLinkPlacementObjectKind objectKind, String stableType) {}

    private static final class CapacityCounters {
        private final CapacityCounter actors = new CapacityCounter();
        private final CapacityCounter spots = new CapacityCounter();
        private final Map<SpotType, CapacityCounter> spotTypes = new HashMap<>();
    }

    private static final class CapacityCounter {
        private long active;
        private long pending;

        private long adjustedValue(long delta, boolean isActive) {
            long value = Math.addExact(isActive ? active : pending, delta);
            if (value < 0) {
                throw new IllegalStateException("placement capacity became negative");
            }
            return value;
        }

        private void set(long value, boolean isActive) {
            if (isActive) {
                active = value;
            } else {
                pending = value;
            }
        }
    }

    private enum DescriptorAdmission {
        ACCEPTED,
        UNAVAILABLE,
        CAPACITY_EXHAUSTED
    }

    private enum State {
        RESERVED,
        PREPARED,
        COMMITTED,
        ABORTED
    }

    private static final class ReservationState {
        private final ZLinkObjectReservation reservation;
        private final ZLinkObjectReservationRequest request;
        private State state;

        private ReservationState(
                ZLinkObjectReservation reservation,
                ZLinkObjectReservationRequest request,
                State state) {
            this.reservation = reservation;
            this.request = request;
            this.state = state;
        }
    }

    private static final class AggregateState {
        private final ZLinkAggregatePrepareRequest request;
        private State state;
        private String storeVersion;

        private AggregateState(ZLinkAggregatePrepareRequest request, State state) {
            this.request = request;
            this.state = state;
        }
    }

    @FunctionalInterface
    interface DescriptorLookup {
        ZLinkMeshNodeDescriptor find(ZLinkMeshNodeDescriptorKey descriptor);
    }
}
