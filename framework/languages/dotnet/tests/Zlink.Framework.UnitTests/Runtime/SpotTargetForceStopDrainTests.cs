using System.Collections.Concurrent;
using System.Diagnostics;
using System.Reflection;
using System.Runtime.ExceptionServices;
using Microsoft.Extensions.DependencyInjection;
using Systems.Zlink.Framework.Runtime.Protocol;
using Xunit.Abstractions;
using Zlink.Framework.Contracts.Messaging;
using Zlink.Framework.Contracts.Spots;
using Zlink.Framework.LocationProvider;
using Zlink.Framework.Runtime;
using Zlink.Framework.Runtime.Backend.Contracts;
using Zlink.Framework.Runtime.Host;
using Zlink.Framework.Runtime.Identifiers;
using Zlink.Framework.Runtime.Locations;
using Zlink.Framework.Runtime.Messaging;
using Zlink.Framework.Runtime.Service;
using Zlink.Framework.Runtime.Spots;

namespace Zlink.Framework.UnitTests
{
    public sealed partial class RelocationRuntimeTests
    {
        [Fact]
        public async Task Cancelled_store_wait_is_followed_by_local_abort_cleanup()
        {
            using var forceStop = new CancellationTokenSource();
            var storeReply = new TaskCompletionSource(
                TaskCreationOptions.RunContinuationsAsynchronously
            );
            var localCleanupStarted = new TaskCompletionSource(
                TaskCreationOptions.RunContinuationsAsynchronously
            );
            var stage = CreateTargetStageForHeldJournal();
            var cleanup = stage.RunAbortCleanupAsync(async () =>
            {
                try
                {
                    await storeReply.Task.WaitAsync(forceStop.Token);
                }
                catch (OperationCanceledException)
                {
                    localCleanupStarted.TrySetResult();
                }
            });

            forceStop.Cancel();
            await localCleanupStarted.Task.WaitAsync(TimeSpan.FromSeconds(5));
            Assert.False(storeReply.Task.IsCompleted);
            Assert.True(await cleanup);
        }
    }
}

namespace Zlink.Framework.UnitTests.Runtime
{
    public sealed partial class RelocationBehaviorConformanceTests
    {
        internal static async Task WaitForSpotPeerPairAsync(
            RelocationBehaviorHost source,
            RelocationBehaviorHost target
        ) =>
            await WaitUntilAsync(() =>
                source
                    .Runtime.GetMeshNodeRuntime(RelocationBehaviorHost.MeshName)
                    .Node.Status()
                    .ActivePeerCount == 1
                && target
                    .Runtime.GetMeshNodeRuntime(RelocationBehaviorHost.MeshName)
                    .Node.Status()
                    .ActivePeerCount == 1
            );
    }
}

namespace Zlink.Framework.UnitTests.Runtime
{
    public sealed class SpotTargetForceStopDrainTests(ITestOutputHelper output)
    {
        [Fact]
        public Task Spot_target_force_stop_cancels_store_read_and_drains_stage() =>
            WithSpotRelocationAsync(
                "store-read",
                null,
                async fixture =>
                {
                    var repository = ActorTargetStopRepository.Install(
                        fixture.Target.Runtime.Registration.Locations,
                        ZLinkUserSpotAuthorityPayloadCodec.AuthorityKey(fixture.SpotId),
                        RelocationBehaviorConformanceTests.ActorTargetStopWait.PrepareReadBack,
                        fixture.Probe.CutoverSendStarted.Task
                    );
                    var forceStopObserved = Signal();
                    using var registration = fixture.Target.Runtime.ForceStopToken.Register(() =>
                        forceStopObserved.TrySetResult()
                    );
                    fixture.StartRelocation();

                    try
                    {
                        await repository.Entered.Task.WaitAsync(ObservationLimit);
                        var shutdown = fixture.StartShutdown();
                        await forceStopObserved.Task.WaitAsync(ObservationLimit);
                        await repository.ObservedCancellation.Task.WaitAsync(ObservationLimit);
                        var stopped = await shutdown.WaitAsync(ObservationLimit);

                        Assert.Equal(
                            ZLinkFrameworkTerminationOutcome.ForceStopped,
                            stopped.Outcome
                        );
                        Assert.True(repository.ObservedCancellation.Task.IsCompletedSuccessfully);
                        Assert.Equal(0, repository.ActiveCallbacks);
                        Assert.Equal(0, fixture.Retire.ActiveStageCount);
                        Assert.Equal(0, fixture.Admission.Active);
                    }
                    finally
                    {
                        repository.Release.TrySetResult();
                    }
                }
            );

        [Fact]
        public Task Spot_target_force_stop_waits_for_held_publish_gate_then_drains_stage() =>
            WithSpotRelocationAsync(
                "publish-gate",
                null,
                async fixture =>
                {
                    fixture.StartRelocation();
                    await fixture.Probe.CutoverSendStarted.Task.WaitAsync(ObservationLimit);
                    var stage = GetStagedTarget(fixture.Retire);
                    Assert.True(await stage.PublishGate.WaitAsync(ObservationLimit));
                    var deadlineObserved = Signal();
                    using var registration = fixture.Target.Runtime.ForceStopToken.Register(() =>
                        deadlineObserved.TrySetResult()
                    );
                    var shutdown = fixture.StartShutdown();

                    try
                    {
                        await deadlineObserved.Task.WaitAsync(ObservationLimit);
                        Assert.False(shutdown.IsCompleted);
                        Assert.Equal(1, fixture.Retire.ActiveStageCount);
                        Assert.Equal(1, fixture.Admission.Active);
                    }
                    finally
                    {
                        stage.PublishGate.Release();
                    }

                    var stopped = await shutdown.WaitAsync(ObservationLimit);
                    Assert.Equal(ZLinkFrameworkTerminationOutcome.ForceStopped, stopped.Outcome);
                    Assert.Equal(0, fixture.Retire.ActiveStageCount);
                    Assert.Equal(0, fixture.Admission.Active);
                }
            );

        [Fact]
        public Task Spot_force_stop_observes_cooperative_replay_handler() =>
            RunForceStopAsync(SpotStopHold.Replay);

        [Fact]
        public Task Spot_force_stop_is_bounded_with_uncooperative_replay_handler() =>
            RunForceStopAsync(SpotStopHold.UncooperativeReplay);

        [Fact]
        public Task Spot_force_stop_cancels_cutover_commit_under_publish_gate() =>
            RunForceStopAsync(SpotStopHold.Commit);

        [Fact]
        public Task Spot_force_stop_cancels_expiration_cleanup_and_drains_stage() =>
            WithSpotRelocationAsync(
                "expired-stage",
                null,
                async fixture =>
                {
                    var repository = SpotForceStopRepository.Install(
                        fixture.Target.Runtime.Registration.Locations,
                        SpotStopHold.ExpiredStageAbort,
                        fixture.Target.Runtime.ForceStopToken
                    );
                    fixture.StartRelocation();
                    await fixture.Probe.CutoverSendStarted.Task.WaitAsync(ObservationLimit);
                    var stage = GetStagedTarget(fixture.Retire);
                    // Drive a cleanup pass at the retention boundary while the stage is unpublished.
                    Volatile.Write(ref stage.SessionRoutesConverged, 1);
                    Assert.True(stage.Terminal.TrySetResult());
                    var cleanupMethod = typeof(ZLinkSpotRetireTargetRuntime).GetMethod(
                        "CleanupExpiredStagesAsync",
                        BindingFlags.Instance | BindingFlags.NonPublic
                    );
                    var cleanup = Assert
                        .IsType<ValueTask>(cleanupMethod!.Invoke(fixture.Retire, [stage.ExpiresAt]))
                        .AsTask();
                    var forceStopObserved = Signal();
                    using var deadline = fixture.Target.Runtime.ForceStopToken.Register(() =>
                        forceStopObserved.TrySetResult()
                    );

                    try
                    {
                        await repository.Entered.Task.WaitAsync(ObservationLimit);
                        Assert.Equal(TargetStageAbortState.Aborting, stage.AbortState);
                        Assert.Equal(1, repository.ActiveCallbacks);
                        var shutdown = fixture.StartShutdown();
                        await forceStopObserved.Task.WaitAsync(ObservationLimit);
                        var stopped = await shutdown.WaitAsync(ObservationLimit);

                        Assert.Equal(
                            ZLinkFrameworkTerminationOutcome.ForceStopped,
                            stopped.Outcome
                        );
                        Assert.Equal(
                            ZLinkFrameworkTerminationReason.DeadlineExceeded,
                            stopped.Reason
                        );
                        Assert.True(repository.Canceled.Task.IsCompletedSuccessfully);
                        Assert.Equal(0, repository.ActiveCallbacks);
                        Assert.Equal(0, fixture.Retire.ActiveStageCount);
                        Assert.Equal(0, fixture.Admission.Active);
                        await cleanup.WaitAsync(ObservationLimit);
                    }
                    finally
                    {
                        repository.Release.TrySetResult();
                        if (!repository.Canceled.Task.IsCompletedSuccessfully)
                            await Assert.ThrowsAsync<IOException>(() =>
                                cleanup.WaitAsync(ObservationLimit)
                            );
                    }
                }
            );

        private static readonly TimeSpan ObservationLimit = TimeSpan.FromSeconds(5);

        private Task RunForceStopAsync(SpotStopHold hold)
        {
            var handler = new ForceStopReplayProbe(hold);
            return WithSpotRelocationAsync(
                hold.ToString(),
                handler,
                async fixture =>
                {
                    var repository = SpotForceStopRepository.Install(
                        fixture.Target.Runtime.Registration.Locations,
                        hold,
                        fixture.Target.Runtime.ForceStopToken
                    );
                    fixture.StartRelocation();

                    try
                    {
                        await fixture.Probe.CutoverSendStarted.Task.WaitAsync(ObservationLimit);
                        var stage = GetStagedTarget(fixture.Retire);
                        if (hold != SpotStopHold.Commit)
                            AddAcceptedReplay(stage, fixture.SpotId);
                        fixture.Probe.ReleaseCutoverSend.TrySetResult();
                        await repository.Entered.Task.WaitAsync(ObservationLimit);
                        if (hold != SpotStopHold.Commit)
                        {
                            await handler.Entered.Task.WaitAsync(ObservationLimit);
                            Assert.False(
                                Assert.IsAssignableFrom<Task>(stage.AdmissionDrainTask).IsCompleted
                            );
                        }
                        Assert.Equal(0, stage.PublishGate.CurrentCount);
                        Assert.Equal(1, fixture.Retire.ActiveStageCount);

                        var elapsed = Stopwatch.StartNew();
                        var shutdown = fixture.StartShutdown();
                        ZLinkFrameworkTerminationResult stopped;
                        try
                        {
                            stopped = await shutdown.WaitAsync(ObservationLimit);
                        }
                        catch (TimeoutException)
                        {
                            output.WriteLine(
                                $"{hold}: ShutdownAsync pending after {elapsed.ElapsedMilliseconds} ms. "
                                    + $"Store canceled={repository.Canceled.Task.IsCompletedSuccessfully}, "
                                    + $"handler canceled={handler.Canceled.Task.IsCompletedSuccessfully}"
                            );
                            throw;
                        }
                        output.WriteLine(
                            $"{hold}: {stopped.Outcome}/{stopped.Reason} after {elapsed.ElapsedMilliseconds} ms"
                        );
                        Assert.Equal(
                            ZLinkFrameworkTerminationOutcome.ForceStopped,
                            stopped.Outcome
                        );
                        Assert.Equal(
                            ZLinkFrameworkTerminationReason.DeadlineExceeded,
                            stopped.Reason
                        );
                        if (hold == SpotStopHold.UncooperativeReplay)
                        {
                            Assert.True(handler.Canceled.Task.IsCompletedSuccessfully);
                            Assert.False(handler.Release.Task.IsCompleted);
                            Assert.False(handler.Exited.Task.IsCompleted);
                            return;
                        }

                        Assert.True(repository.Canceled.Task.IsCompletedSuccessfully);
                        Assert.Equal(0, repository.ActiveCallbacks);
                        Assert.Equal(0, fixture.Retire.ActiveStageCount);
                        Assert.Equal(0, fixture.Admission.Active);
                        if (hold == SpotStopHold.Replay)
                            Assert.True(handler.Exited.Task.IsCompletedSuccessfully);
                    }
                    finally
                    {
                        handler.Release.TrySetResult();
                        repository.Release.TrySetResult();
                        if (handler.Entered.Task.IsCompletedSuccessfully)
                            await handler.Exited.Task.WaitAsync(ObservationLimit);
                    }
                }
            );
        }

        private static async Task WithSpotRelocationAsync(
            string scenario,
            ForceStopReplayProbe? handler,
            Func<SpotRelocationFixture, Task> test
        )
        {
            using var flowListener = Environment.GetEnvironmentVariable(
                RelocationBehaviorHost.FlowPathEnvironmentVariable
            )
                is { } flowPath
                ? new TestHostMessageFlowListener($"{flowPath}.{scenario}")
                : null;
            using var debugCapture = new SealStageDebugCapture();
            var trace = new RelocationBehaviorTrace();
            if (handler is not null)
                trace.ConfigureTarget = context =>
                    context.Handlers.AddPacket<ForceStopReplayHandler<ForceStopReplay>>();
            trace.ReleaseJoinHandler.TrySetResult();
            trace.ReleaseTargetLifecycle.TrySetResult();
            trace.ReleaseSourceLeave.TrySetResult();
            var probe = new CanonicalRelocationTransportProbe(trace);
            probe.ReleasePrepareCall.TrySetResult();
            var store = new ZLinkInMemoryProviderLocationStore();
            var roots = new SynchronizedRelocationStore();
            var spotId = $"force-stop-spot-{Guid.NewGuid():N}";
            await using var source = await StartHostAsync("source");
            _ = await source
                .Services.GetRequiredService<IZLinkSpotManager>()
                .GetOrCreate(spotId, RelocationBehaviorHost.SpotType)
                .InMesh(RelocationBehaviorHost.MeshName)
                .Request(ZLinkMessage.Empty)
                .Timeout(TimeSpan.FromSeconds(10))
                .Async();
            await using var target = await StartHostAsync("target");
            await RelocationBehaviorConformanceTests.WaitForSpotPeerPairAsync(source, target);
            var fixture = new SpotRelocationFixture(source, target, probe, spotId);
            try
            {
                await test(fixture);
            }
            finally
            {
                await fixture.FinishAsync();
            }

            Task<RelocationBehaviorHost> StartHostAsync(string node) =>
                RelocationBehaviorHost.StartAsync(
                    node,
                    trace,
                    store,
                    roots,
                    registerTargetSpot: true,
                    canonicalTransportProbe: probe,
                    relocateSpots: true,
                    configureServices: handler is null
                        ? null
                        : services => services.AddSingleton(handler)
                );
        }

        private static TaskCompletionSource Signal() =>
            new(TaskCreationOptions.RunContinuationsAsynchronously);

        private sealed class SpotRelocationFixture(
            RelocationBehaviorHost source,
            RelocationBehaviorHost target,
            CanonicalRelocationTransportProbe probe,
            string spotId
        )
        {
            private Task<ZLinkFrameworkRelocationResult>? _relocation;
            private Task<ZLinkFrameworkTerminationResult>? _shutdown;

            internal RelocationBehaviorHost Target { get; } = target;
            internal CanonicalRelocationTransportProbe Probe { get; } = probe;
            internal string SpotId { get; } = spotId;
            internal ZLinkSpotRetireTargetRuntime Retire { get; } =
                target.Services.GetRequiredService<ZLinkSpotRetireTargetRuntime>();
            internal ZLinkActivationConcurrencyAdmission Admission { get; } =
                target.Runtime.GetSpotNodeRuntime(target.LocalNodeRid).ActivationAdmission;

            internal void StartRelocation() =>
                _relocation = source
                    .Services.GetRequiredService<IZLinkFrameworkRuntime>()
                    .RelocateAsync(
                        new ZLinkFrameworkRelocationOptions
                        {
                            Mode = ZLinkFrameworkRelocationMode.PlannedMaintenance,
                            Deadline = TimeSpan.FromSeconds(10),
                        },
                        CancellationToken.None
                    )
                    .AsTask();

            internal Task<ZLinkFrameworkTerminationResult> StartShutdown() =>
                _shutdown = Target
                    .Services.GetRequiredService<IZLinkFrameworkRuntime>()
                    .ShutdownAsync(TimeSpan.FromMilliseconds(100))
                    .AsTask();

            internal async Task FinishAsync()
            {
                if (_shutdown is not null)
                    await _shutdown.WaitAsync(ObservationLimit);
                try
                {
                    if (Probe.CutoverSendSubmitted.Task.IsCompletedSuccessfully)
                    {
                        await source
                            .Services.GetRequiredService<IZLinkFrameworkRuntime>()
                            .ShutdownAsync(TimeSpan.FromMilliseconds(100));
                    }
                    else
                    {
                        await source.Runtime.ForceStopAsync(CancellationToken.None);
                    }
                }
                finally
                {
                    Probe.ReleaseCutoverSend.TrySetResult();
                }
                if (_relocation is not null)
                    _ = await _relocation.WaitAsync(TimeSpan.FromSeconds(10));
            }
        }

        private static void AddAcceptedReplay(TargetStage stage, string spotId)
        {
            var header = ZLinkEnvelopeCodec.EncodeHeader(
                new(
                    ZLinkMessageKind.Command,
                    stage.SourceMeshName,
                    "force-stop-replay",
                    "application/json",
                    null,
                    null,
                    null,
                    null,
                    null
                )
            );
            using var received = new ZLinkBackendRouteReceived(
                [header, Message.From("{}"u8.ToArray())],
                stage.SourceNodeRid,
                spotId,
                null,
                null,
                targetNodeGeneration: stage.TargetNodeLifecycleGeneration,
                authorityOwnerGeneration: stage.SpotParticipant.AuthorityOwnerGeneration,
                ownerLeaseGeneration: checked((ulong)stage.SourceOwner.LeaseGeneration),
                sourceNodeGeneration: stage.SourceNodeLifecycleGeneration,
                requestSource: new(
                    stage.SourceOwner.OwnerId,
                    checked((ulong)stage.SourceOwner.LeaseGeneration),
                    stage.SourceNodeRid,
                    stage.SourceNodeLifecycleGeneration
                )
            );
            Assert.True(
                ZLinkSpotRetireTargetRuntime.TrySetHeldRecords(
                    stage,
                    [new(1, ZLinkSpotAcceptedJournal.Encode(received))]
                )
            );
        }

        private static TargetStage GetStagedTarget(ZLinkSpotRetireTargetRuntime target)
        {
            var stagedField = typeof(ZLinkSpotRetireTargetRuntime).GetField(
                "_staged",
                BindingFlags.Instance | BindingFlags.NonPublic
            );
            var staged = Assert.IsType<
                ConcurrentDictionary<ZLinkAggregateFence, ITargetStageEntry>
            >(stagedField!.GetValue(target));
            return Assert.Single(staged.Values.OfType<TargetStage>());
        }
    }

    internal enum SpotStopHold
    {
        Replay,
        UncooperativeReplay,
        Commit,
        ExpiredStageAbort,
    }

    [ZLinkPacket("force-stop-replay")]
    internal sealed record ForceStopReplay;

    internal sealed class ForceStopReplayProbe(SpotStopHold hold)
    {
        internal TaskCompletionSource Entered { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        internal TaskCompletionSource Release { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        internal TaskCompletionSource Canceled { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        internal TaskCompletionSource Exited { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);

        internal async ValueTask HandleAsync(CancellationToken cancellationToken)
        {
            using var registration = cancellationToken.Register(() => Canceled.TrySetResult());
            Entered.SetResult();
            try
            {
                await Release.Task.WaitAsync(
                    hold == SpotStopHold.UncooperativeReplay
                        ? CancellationToken.None
                        : cancellationToken
                );
            }
            finally
            {
                Exited.SetResult();
            }
        }
    }

    internal sealed class ForceStopReplayHandler<T>(ForceStopReplayProbe probe)
        : IZLinkSpotPacketHandler<BehaviorTargetSpot, ForceStopReplay>
    {
        public ValueTask HandleAsync(
            BehaviorTargetSpot spot,
            IZLinkMessageContext context,
            ForceStopReplay message,
            CancellationToken cancellationToken
        ) => probe.HandleAsync(cancellationToken);
    }

    public class SpotForceStopRepository : DispatchProxy
    {
        private IZLinkLocationRepository _inner = null!;
        private SpotStopHold _hold;
        private CancellationToken _forceStopToken;
        private int _held;
        private int _activeCallbacks;
        internal int ActiveCallbacks => Volatile.Read(ref _activeCallbacks);
        internal TaskCompletionSource Entered { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        internal TaskCompletionSource Release { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        internal TaskCompletionSource Canceled { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);

        internal static SpotForceStopRepository Install(
            ZLinkLocationRegistration registration,
            SpotStopHold hold,
            CancellationToken forceStopToken
        )
        {
            var repository = Create<IZLinkLocationRepository, SpotForceStopRepository>();
            var proxy = (SpotForceStopRepository)repository;
            proxy._inner = registration.ResolveStore()!;
            proxy._hold = hold;
            proxy._forceStopToken = forceStopToken;
            registration._repository = repository;
            return proxy;
        }

        protected override object? Invoke(MethodInfo? method, object?[]? args)
        {
            if (
                _hold == SpotStopHold.ExpiredStageAbort
                && method!.Name == nameof(IZLinkLocationRepository.AbortAggregateAsync)
                && args is [ZLinkAggregateFence, CancellationToken abortToken]
                && Interlocked.Exchange(ref _held, 1) == 0
            )
                return HoldAsync<ZLinkAggregateAbortResult>(abortToken);
            if (
                _hold == SpotStopHold.Commit
                && method!.Name == nameof(IZLinkLocationRepository.CommitAggregateAsync)
                && args
                    is [
                        ZLinkAggregateFence,
                        IReadOnlyList<ZLinkRelocationCompletionEntry>,
                        CancellationToken commitToken,
                    ]
                && Interlocked.Exchange(ref _held, 1) == 0
            )
                return HoldAsync<ZLinkAggregateCommitResult>(commitToken);
            if (
                _hold is SpotStopHold.Replay or SpotStopHold.UncooperativeReplay
                && method!.Name == nameof(IZLinkLocationRepository.PrepareAggregateAsync)
                && args
                    is [
                        ZLinkAggregatePrepareRequest { ClearRelocation: true },
                        CancellationToken normalizeToken,
                    ]
                && Interlocked.Exchange(ref _held, 1) == 0
            )
                return HoldAsync<ZLinkAggregatePrepareResult>(
                    _hold == SpotStopHold.UncooperativeReplay ? _forceStopToken : normalizeToken
                );
            try
            {
                return method!.Invoke(_inner, args);
            }
            catch (TargetInvocationException error) when (error.InnerException is not null)
            {
                ExceptionDispatchInfo.Throw(error.InnerException);
                throw;
            }
        }

        private async ValueTask<T> HoldAsync<T>(CancellationToken cancellationToken)
        {
            Interlocked.Increment(ref _activeCallbacks);
            try
            {
                Entered.SetResult();
                await Release.Task.WaitAsync(cancellationToken);
                throw new IOException("The trial released the held Store write during cleanup.");
            }
            catch (OperationCanceledException) when (cancellationToken.IsCancellationRequested)
            {
                Canceled.SetResult();
                throw;
            }
            finally
            {
                Interlocked.Decrement(ref _activeCallbacks);
            }
        }
    }
}
