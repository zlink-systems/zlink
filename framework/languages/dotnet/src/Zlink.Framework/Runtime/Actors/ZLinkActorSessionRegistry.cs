using Systems.Zlink.Framework.Runtime.Protocol;
using Zlink.Framework.Runtime.Execution;
using Zlink.Framework.Runtime.Spots;
using static Zlink.Framework.Runtime.Execution.ZLinkStateLaneWait;

namespace Zlink.Framework.Runtime.Actors;

internal sealed class ZLinkActorSessionRegistry(
    IServiceProvider? services = null,
    Action<string>? handoffDiagnostic = null,
    TimeSpan? sessionBindingTombstoneRetention = null,
    ZLinkStateLane? lane = null,
    TimeProvider? timeProvider = null,
    TimeSpan? sourceMembershipRetention = null
)
{
    private readonly ZLinkStateLane _lane = lane ?? new();
    private readonly Dictionary<ZLinkActorId, ZLinkActorRuntimeState> _states = [];
    private readonly Dictionary<
        SourceMembershipKey,
        SourceMembershipEntry
    > _sourceMembershipNotices = [];

    internal sealed record SourceMembershipNotice(
        ServiceWireCodec.ActorRef ActorRef,
        ServiceWireCodec.SpotMembership PreviousMembership,
        ulong PreviousAuthorityOwnerGeneration,
        RoutingId TargetNodeRid,
        ulong TargetNodeGeneration,
        IZLinkActor Actor,
        ZLinkSpotActivation? UserSpot,
        ZLinkEntrySpotActivation? EntrySpot,
        TimeSpan JoinDeadline = default
    )
    {
        internal SourceMembershipKey Key =>
            new(TargetNodeRid, TargetNodeGeneration, ActorRef, PreviousMembership);
    }

    internal readonly record struct SourceMembershipKey(
        RoutingId Sender,
        ulong Generation,
        ServiceWireCodec.ActorRef Actor,
        ServiceWireCodec.SpotMembership PreviousMembership
    );

    private readonly record struct SourceMembershipEntry(
        SourceMembershipNotice Notice,
        SourceMembershipPhase Phase,
        ITimer? Expiration = null
    );

    private enum SourceMembershipPhase
    {
        AwaitingSettlement,
        Received,
        Committed,
    }

    internal async ValueTask<Action> RegisterSourceMembershipNoticeAsync(
        SourceMembershipNotice notice
    )
    {
        var key = notice.Key;
        await _lane
            .RunAsync(() =>
            {
                RemoveSourceMembershipNotice(key);
                _sourceMembershipNotices[key] = new(
                    notice,
                    SourceMembershipPhase.AwaitingSettlement
                );
            })
            .ConfigureAwait(false);
        var registered = new WeakReference<SourceMembershipNotice>(notice);
        return () =>
            _lane.TryPost(() =>
            {
                if (
                    _sourceMembershipNotices.TryGetValue(key, out var current)
                    && registered.TryGetTarget(out var expected)
                    && ReferenceEquals(current.Notice, expected)
                )
                    RemoveSourceMembershipNotice(key);
            });
    }

    internal ValueTask<(
        bool Matched,
        SourceMembershipNotice? Ready
    )> ReceiveSourceMembershipNoticeAsync(
        RoutingId sender,
        ulong senderGeneration,
        ServiceWireCodec.ActorLeft29 command
    ) =>
        _lane.RunAsync<(bool, SourceMembershipNotice?)>(() =>
        {
            var key = new SourceMembershipKey(
                sender,
                senderGeneration,
                command.Actor,
                command.PreviousMembership
            );
            if (
                !_sourceMembershipNotices.TryGetValue(key, out var entry)
                || command.CurrentAuthorityOwnerGeneration.Value
                    <= entry.Notice.PreviousAuthorityOwnerGeneration
            )
                return (false, null);

            return ObserveSourceMembership(key, entry, SourceMembershipPhase.Received);
        });

    internal ValueTask<SourceMembershipNotice?> ConfirmSourceMembershipCommitAsync(
        SourceMembershipNotice notice
    ) =>
        _lane.RunAsync<SourceMembershipNotice?>(() =>
        {
            var key = notice.Key;
            if (
                !_sourceMembershipNotices.TryGetValue(key, out var entry)
                || !ReferenceEquals(entry.Notice, notice)
            )
                return null;

            return ObserveSourceMembership(key, entry, SourceMembershipPhase.Committed).Ready;
        });

    private (bool Matched, SourceMembershipNotice? Ready) ObserveSourceMembership(
        SourceMembershipKey key,
        SourceMembershipEntry entry,
        SourceMembershipPhase observed
    )
    {
        if (entry.Phase == observed)
            return (false, null);
        if (entry.Phase == SourceMembershipPhase.AwaitingSettlement)
        {
            ITimer? expiration = null;
            if (
                observed == SourceMembershipPhase.Committed
                && sourceMembershipRetention is { } retention
            )
            {
                var clock = timeProvider ?? TimeProvider.System;
                var joinRemaining = entry.Notice.JoinDeadline - clock.GetElapsedTime(0);
                expiration = clock.CreateTimer(
                    _ => ExpireSourceMembershipNotice(key, entry.Notice),
                    null,
                    retention >= joinRemaining ? retention : joinRemaining,
                    Timeout.InfiniteTimeSpan
                );
            }
            _sourceMembershipNotices[key] = entry with
            {
                Phase = observed,
                Expiration = expiration,
            };
            return (true, null);
        }

        RemoveSourceMembershipNotice(key);
        return (true, entry.Notice);
    }

    internal ValueTask<int> CountSourceMembershipNoticesAsync() =>
        _lane.RunAsync(() => _sourceMembershipNotices.Count);

    private void ExpireSourceMembershipNotice(
        SourceMembershipKey key,
        SourceMembershipNotice expected
    ) =>
        _lane.TryPost(() =>
        {
            if (
                _sourceMembershipNotices.TryGetValue(key, out var entry)
                && ReferenceEquals(entry.Notice, expected)
            )
            {
                RemoveSourceMembershipNotice(key);
                handoffDiagnostic?.Invoke(
                    $"source_leave_expired actor={key.Actor.ActorId.Value} sender={key.Sender} generation={key.Generation}"
                );
            }
        });

    private void RemoveSourceMembershipNotice(SourceMembershipKey key)
    {
        if (_sourceMembershipNotices.Remove(key, out var entry))
            entry.Expiration?.Dispose();
    }

    internal void RetireSourceMembershipNotices(RoutingId sender, ulong senderGeneration) =>
        _lane.TryPost(() =>
        {
            foreach (var key in _sourceMembershipNotices.Keys)
                if (key.Sender == sender && key.Generation == senderGeneration)
                    RemoveSourceMembershipNotice(key);
        });

    public ZLinkActorRuntimeState GetOrCreate(ZLinkActorId actorId) =>
        AwaitStateLane(GetOrCreateAsync(actorId));

    internal ValueTask<ZLinkActorRuntimeState> GetOrCreateAsync(ZLinkActorId actorId) =>
        _lane.RunAsync(() =>
        {
            if (_states.TryGetValue(actorId, out var existing))
                return existing;

            var created = new ZLinkActorRuntimeState(
                actorId,
                handoffDiagnostic: handoffDiagnostic,
                sessionBindingTombstoneRetention: sessionBindingTombstoneRetention,
                services: services
            );
            created._dispatchMailbox.ExecutionAllowed = () => created.ExecutionStatus;
            _states.Add(actorId, created);
            return created;
        });

    public bool TryGet(ZLinkActorId actorId, out ZLinkActorRuntimeState state)
    {
        var lookup = AwaitStateLane(
            _lane.RunAsync(() =>
            {
                var found = _states.TryGetValue(actorId, out var current);
                return (found, current);
            })
        );
        state = lookup.current!;
        return lookup.found;
    }

    public bool TryRemove(ZLinkActorId actorId, ZLinkActorRuntimeState state)
    {
        return AwaitStateLane(
            _lane.RunAsync(() =>
            {
                if (
                    _states.TryGetValue(actorId, out var existing)
                    && ReferenceEquals(existing, state)
                    && state.SessionId is null
                    && state.Activation is null
                )
                    return _states.Remove(actorId);
                return false;
            })
        );
    }

    public void RemoveIfCurrent(ZLinkActorId actorId, ZLinkActorRuntimeState state)
    {
        AwaitStateLane(
            _lane.RunAsync(() =>
            {
                if (
                    _states.TryGetValue(actorId, out var existing)
                    && ReferenceEquals(existing, state)
                )
                    _states.Remove(actorId);
            })
        );
    }

    public async ValueTask ResetGenerationAsync(
        CancellationToken cancellationToken = default,
        Action<Exception>? detachedCleanupFailure = null,
        Func<Task, ValueTask>? join = null
    )
    {
        // The reset call itself is the force-stop admission boundary. Fence
        // the snapshot before clearing it so the registry cannot publish a
        // successor while the previous runtime generation is still usable.
        var states = await _lane
            .RunAsync(() =>
            {
                var snapshot = _states.Values.ToArray();
                foreach (var state in snapshot)
                    state.FenceRuntimeGeneration(ZLinkObjectExecutionStatus.Stopped);
                _states.Clear();
                foreach (var entry in _sourceMembershipNotices.Values)
                    entry.Expiration?.Dispose();
                _sourceMembershipNotices.Clear();
                return snapshot;
            })
            .ConfigureAwait(false);
        var cleanup = Task.WhenAll(
            states.Select(static state =>
                state.InvalidateRuntimeGenerationAfterDispatchesAsync().AsTask()
            )
        );
        if (join is not null)
        {
            await join(cleanup).ConfigureAwait(false);
            return;
        }
        if (!cancellationToken.CanBeCanceled)
        {
            await cleanup.ConfigureAwait(false);
            return;
        }

        try
        {
            await cleanup.WaitAsync(cancellationToken).ConfigureAwait(false);
        }
        catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
        {
            _ = ObserveDetachedCleanupAsync(cleanup, detachedCleanupFailure);
            throw;
        }
    }

    private static async Task ObserveDetachedCleanupAsync(
        Task cleanup,
        Action<Exception>? reportFailure
    )
    {
        try
        {
            await cleanup.ConfigureAwait(false);
        }
        catch (Exception exception)
        {
            reportFailure?.Invoke(exception);
        }
    }

    public ZLinkActorRuntimeState[] Snapshot()
    {
        return AwaitStateLane(SnapshotAsync());
    }

    internal ValueTask<ZLinkActorRuntimeState[]> SnapshotAsync() =>
        _lane.RunAsync(() => _states.Values.ToArray());

    /// <summary>Actors activated on the named MeshNode, counted without copying the registry.</summary>
    public int CountActive(string meshName)
    {
        return AwaitStateLane(
            _lane.RunAsync(() =>
                _states.Values.Count(state =>
                    state.Actor is not null
                    && StringComparer.Ordinal.Equals(state.MeshName, meshName)
                )
            )
        );
    }
}
