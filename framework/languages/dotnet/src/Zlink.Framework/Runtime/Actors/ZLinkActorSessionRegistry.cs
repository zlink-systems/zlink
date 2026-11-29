using Zlink.Framework.Runtime.Execution;
using static Zlink.Framework.Runtime.Execution.ZLinkStateLaneWait;

namespace Zlink.Framework.Runtime.Actors;

internal sealed class ZLinkActorSessionRegistry(
    IServiceProvider? services = null,
    Action<string>? handoffDiagnostic = null,
    TimeSpan? sessionBindingTombstoneRetention = null,
    ZLinkStateLane? lane = null
)
{
    private readonly ZLinkStateLane _lane = lane ?? new();
    private readonly Dictionary<ZLinkActorId, ZLinkActorRuntimeState> _states = [];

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
        var states = AwaitStateLane(
            _lane.RunAsync(() =>
            {
                var snapshot = _states.Values.ToArray();
                foreach (var state in snapshot)
                    state.FenceRuntimeGeneration(ZLinkObjectExecutionStatus.Stopped);
                _states.Clear();
                return snapshot;
            })
        );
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
