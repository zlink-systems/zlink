using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Logging;
using Zlink.Framework.Contracts.Locations;
using Zlink.Framework.Contracts.Messaging;
using Zlink.Framework.Runtime.Backend.Contracts;
using Zlink.Framework.Runtime.Spots;

namespace Zlink.Framework.UnitTests.Runtime;

public sealed partial class EntrySpotActorDispatchTests
{
    [Theory]
    [InlineData(ZLinkSpotCloseReason.RelocationOut, false, false)]
    [InlineData(ZLinkSpotCloseReason.RelocationOut, true, false)]
    [InlineData(ZLinkSpotCloseReason.RelocationOut, false, true)]
    [InlineData(ZLinkSpotCloseReason.HostShutdown, false, false)]
    [InlineData(null, false, false)]
    public async Task CommittedSourceLeave_AfterPerActorShellClosed(
        ZLinkSpotCloseReason? closeReason,
        bool closingFails,
        bool cancelDrain
    )
    {
        var log = new SourceLeaveLogger();
        await using var services = new ServiceCollection()
            .AddLogging(builder => builder.AddProvider(log))
            .BuildServiceProvider();
        var runtime = CreateSourceNoticeRuntime(services);
        await using var activation = new ZLinkUserSpotActivation(
            runtime,
            services.CreateAsyncScope(),
            new CapturingSpot(),
            "source-spot",
            RoutingId.From("source-node"),
            "source-node",
            "channel",
            TimeSpan.FromSeconds(1),
            ZLinkUserSpotExecutionMode.PerActor
        );
        var closingFailure = closingFails ? new InvalidOperationException("closing failed") : null;
        var spot = new OneWayLeaveUserSpot(activation) { ClosingFailure = closingFailure };
        activation.AttachSpot(spot);
        await activation.BindDescriptorsAsync(CancellationToken.None);
        var actorRef = new ZLinkBackendActorRef(RoutingId.From("source-node"), "actor-a", 1);
        var actor = RegisterProbeActor(runtime, actorRef);
        var state = runtime.GetOrCreateActorState(actorRef.ActorId);
        activation.StageRelocatedPerActorMember(actor, state);
        activation.PublishRelocatedPerActorMember(actor, state);

        var notice = SourceNotice() with
        {
            ActorRef = new(new(actorRef.ActorId), new(actorRef.Generation)),
            PreviousMembership = new(new(new(activation.SpotId), new(activation.ObjectGeneration))),
            Actor = actor,
            UserSpot = activation,
        };
        await activation.PublishPerActorShellRelocationPlanAsync(
            new ZLinkPerActorShellRelocationPlan(
                notice.TargetNodeRid,
                notice.TargetNodeGeneration,
                new ZLinkLocationOwnerToken("target-owner", 2),
                3,
                DateTimeOffset.UtcNow + TimeSpan.FromSeconds(5)
            )
        );
        if (closeReason == ZLinkSpotCloseReason.RelocationOut)
        {
            var shellSeal = await activation.TrySealPerActorShellRelocationAsync();
            Assert.NotNull(shellSeal);
            var (committed, held) = await activation.CommitRelocationAsync(
                shellSeal,
                preserveActorExecution: true
            );
            Assert.True(committed);
            Assert.Empty(held);
        }

        var sessions = runtime._actorSessionManager;
        state.Handoff.BeginCapture();
        var releaseNotice = await sessions.RegisterSourceMembershipNoticeAsync(notice);
        state.Handoff.SealCapture(new SourceRetirementReservation(), releaseNotice);
        _ = state.Handoff.FreezeCaptureCommitBoundary();
        var target = new ZLinkBackendActorRef(
            notice.TargetNodeRid,
            actorRef.ActorId,
            actorRef.Generation
        );
        _ = state.Handoff.CutoverCaptureToMessageFollow(
            0,
            actorRef,
            target,
            "mesh",
            1,
            notice.TargetNodeGeneration,
            1,
            2,
            1,
            2,
            TimeSpan.FromSeconds(1)
        );
        await sessions.ConfirmSourceMembershipCommitAsync(notice);

        using var timeout = new CancellationTokenSource(TimeSpan.FromSeconds(5));
        var drained = activation.WaitForPerActorMembersDrainedAsync(timeout.Token);
        Assert.Equal(1, activation.JoinedActorCount);
        Assert.False(drained.IsCompleted);

        if (closeReason == ZLinkSpotCloseReason.RelocationOut)
        {
            using var cleanup = CancellationTokenSource.CreateLinkedTokenSource(timeout.Token);
            var messageFollow = new TaskCompletionSource(
                TaskCreationOptions.RunContinuationsAsynchronously
            );
            var closing = activation
                .InvokePerActorRelocationClosingAfterDrainAsync(messageFollow.Task, cleanup.Token)
                .AsTask();
            Assert.False(closing.IsCompleted);
            Assert.False(spot.ClosingInvoked.Task.IsCompleted);
            await sessions.FinalizeMigratedSourceAsync(state, actorRef, timeout.Token);
            await drained;
            if (cancelDrain)
                cleanup.Cancel();
            else
                messageFollow.SetResult();
            if (closingFailure is null)
                await closing.WaitAsync(timeout.Token);
            else
                Assert.Same(
                    closingFailure,
                    await Assert.ThrowsAsync<InvalidOperationException>(() =>
                        closing.WaitAsync(timeout.Token)
                    )
                );
        }
        else
        {
            await sessions.FinalizeMigratedSourceAsync(state, actorRef, timeout.Token);
            await drained;
            if (closeReason is { } reason)
                await activation.CloseAsync(
                    reason,
                    DateTimeOffset.UtcNow + TimeSpan.FromSeconds(5),
                    timeout.Token
                );
        }

        await activation.DisposeAsync();
        Assert.True(activation.IsDisposed);
        Assert.Null(state.Actor);
        Assert.Equal(0, activation.JoinedActorCount);
        if (closeReason is { } expectedReason)
            Assert.Equal(expectedReason, await spot.ClosingInvoked.Task.WaitAsync(timeout.Token));
        else
            Assert.False(spot.ClosingInvoked.Task.IsCompleted);

        var failures = new AuditRuntimeFailureReporter();
        runtime.ErrorSink.UnhandledCallbackException += failures.ReportHandlerException;
        await sessions.SubmitSourceMembershipLeaveAsync(
            notice.TargetNodeRid,
            notice.TargetNodeGeneration,
            SourceCommand(notice)
        );

        Assert.False(spot.Probe.Started.Task.IsCompleted);
        if (closeReason == ZLinkSpotCloseReason.RelocationOut && !closingFails && !cancelDrain)
        {
            Assert.Empty(failures.Failures);
            var diagnostic = await log.Messages.Reader.ReadAsync(timeout.Token);
            Assert.Equal(LogLevel.Information, diagnostic.Level);
            Assert.StartsWith("source_leave_relocation_closed ", diagnostic.Message);

            await sessions.SubmitSourceMembershipLeaveAsync(
                notice.TargetNodeRid,
                notice.TargetNodeGeneration,
                SourceCommand(notice)
            );
            var unmatched = await log.Messages.Reader.ReadAsync(timeout.Token);
            Assert.Equal(LogLevel.Information, unmatched.Level);
            Assert.StartsWith("source_leave_unmatched ", unmatched.Message);
            Assert.Empty(failures.Failures);
        }
        else
        {
            var failure = Assert.IsType<ZLinkFrameworkException>(Assert.Single(failures.Failures));
            Assert.Equal(ZLinkFrameworkErrorKind.ShuttingDown, failure.Kind);
        }
        const string deliveryBoundary = "source_leave_test_complete";
        runtime.LogActorHandoff(deliveryBoundary);
        var terminal = await log.Messages.Reader.ReadAsync(timeout.Token);
        Assert.Equal(deliveryBoundary, terminal.Message);
    }

    [Fact]
    public async Task CommittedSourceLeave_ClosedEntryQueueReportsOnce()
    {
        using var services = new ServiceCollection().BuildServiceProvider();
        var (entry, runtime) = CreateActivationWithRuntime(
            services,
            new CapturingSpot(),
            typeof(OneWayLeaveEntrySpot)
        );
        var actor = RegisterProbeActor(
            runtime,
            new ZLinkBackendActorRef(RoutingId.From("entry-node"), "actor-a", 1)
        );
        var source = Assert.IsType<OneWayLeaveEntrySpot>(entry.EntrySpot);
        entry.Configure();
        Assert.True(entry.TryResolveActorLeft(actor.GetType(), out _));
        await entry.DisposeAsync();
        var reportCount = 0;
        var failure = new TaskCompletionSource<Exception>(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        runtime.ErrorSink.UnhandledCallbackException += exception =>
        {
            Interlocked.Increment(ref reportCount);
            failure.TrySetResult(exception);
        };
        entry.SubmitActorLeft(actor);
        Assert.False(source.Probe.Started.Task.IsCompleted);
        var reported = Assert.IsType<ZLinkFrameworkException>(
            await failure.Task.WaitAsync(TimeSpan.FromSeconds(5))
        );
        Assert.Equal(ZLinkFrameworkErrorKind.ShuttingDown, reported.Kind);
        Assert.Equal(1, reportCount);
    }

    [Fact]
    public async Task CommittedSourceLeave_ClosedUserSpotQueueReportsOnce()
    {
        var (runtime, actorRef) = await CreateStartedRuntimeAsync(
            new CapturingSpotNode(),
            userSpotType: typeof(OneWayLeaveUserSpot)
        );
        try
        {
            var actor = RegisterProbeActor(runtime, actorRef);
            var source = await runtime.CreateAsync<OneWayLeaveUserSpot>();
            var activation = runtime
                .GetSpotNodeRuntime("entry")
                .Spots.Single(spot => spot.SpotId == source.Spot.SpotId);
            var probe = Assert.IsType<OneWayLeaveUserSpot>(activation.Spot).Probe;
            Assert.IsType<ZLinkActorJoinResult.Accepted>(
                await runtime.JoinActorAsync(source.Spot.SpotId, actor, ZLinkMessage.Empty)
            );
            await activation.DisposeAsync();

            var failures = new AuditRuntimeFailureReporter();
            runtime.ErrorSink.UnhandledCallbackException += failures.ReportHandlerException;
            activation.SubmitMigratedActorLeft(actor);

            Assert.False(probe.Started.Task.IsCompleted);
            var failure = Assert.IsType<ZLinkFrameworkException>(Assert.Single(failures.Failures));
            Assert.Equal(ZLinkFrameworkErrorKind.ShuttingDown, failure.Kind);
        }
        finally
        {
            await runtime.StopAsync(CancellationToken.None);
        }
    }

    [Theory]
    [InlineData(false, false)]
    [InlineData(true, false)]
    [InlineData(false, true)]
    [InlineData(true, true)]
    public async Task CommittedSourceLeave_DoesNotBlockJoinAndReportsFailureOnce(
        bool entrySource,
        bool deferred
    )
    {
        var (runtime, actorRef) = await CreateStartedRuntimeAsync(
            new CapturingSpotNode(),
            entrySpotType: entrySource ? typeof(OneWayLeaveEntrySpot) : null,
            userSpotType: typeof(OneWayLeaveUserSpot)
        );
        OneWayLeaveProbe? probe = null;
        Zlink.Framework.Runtime.Spots.ZLinkSpotActivation? sourceActivation = null;
        Task<ZLinkActorJoinResult>? join = null;
        var reportCount = 0;
        try
        {
            var actor = RegisterProbeActor(runtime, actorRef);
            if (entrySource)
                probe = Assert
                    .IsType<OneWayLeaveEntrySpot>(
                        runtime.GetSpotNodeRuntime("entry").EntrySpotActivation!.EntrySpot
                    )
                    .Probe;
            else
            {
                var source = await runtime.CreateAsync<OneWayLeaveUserSpot>();
                Assert.IsType<ZLinkActorJoinResult.Accepted>(
                    await runtime.JoinActorAsync(source.Spot.SpotId, actor, ZLinkMessage.Empty)
                );
                sourceActivation = runtime
                    .GetSpotNodeRuntime("entry")
                    .Spots.Single(activation => activation.SpotId == source.Spot.SpotId);
                probe = Assert.IsType<OneWayLeaveUserSpot>(sourceActivation.Spot).Probe;
            }
            var failure = new TaskCompletionSource<Exception>(
                TaskCreationOptions.RunContinuationsAsynchronously
            );
            runtime.ErrorSink.UnhandledCallbackException += exception =>
            {
                Interlocked.Increment(ref reportCount);
                failure.TrySetResult(exception);
            };
            var target = await runtime.CreateAsync<OneWayLeaveUserSpot>();
            if (deferred)
            {
                using (var handler = ZLinkDeferredActorJoinHandlerScope.Open())
                {
                    actor.Context.JoinSpot(target.Spot.SpotId, ZLinkMessage.Empty).Defer();
                    handler.Complete();
                }
                Assert.IsType<ZLinkActorJoinCompletion.Accepted>(
                    await actor.JoinCompletion.Task.WaitAsync(TimeSpan.FromSeconds(5))
                );
            }
            else
            {
                join = runtime
                    .JoinActorAsync(target.Spot.SpotId, actor, ZLinkMessage.Empty)
                    .AsTask();
                Assert.IsType<ZLinkActorJoinResult.Accepted>(
                    await join.WaitAsync(TimeSpan.FromSeconds(5))
                );
            }
            if (sourceActivation is not null)
                Assert.Equal(0, sourceActivation.JoinedActorCount);
            Assert.Equal(target.Spot.SpotId, actor.Context.SpotId);
            await probe.Started.Task.WaitAsync(TimeSpan.FromSeconds(5));
            Assert.False(probe.Release.Task.IsCompleted);
            Assert.IsType<ZLinkActorJoinResult.Accepted>(
                await runtime
                    .JoinActorAsync(target.Spot.SpotId, actor, ZLinkMessage.Empty)
                    .AsTask()
                    .WaitAsync(TimeSpan.FromSeconds(5))
            );
            probe.Release.SetResult();
            Assert.Same(probe.Failure, await failure.Task.WaitAsync(TimeSpan.FromSeconds(5)));
        }
        finally
        {
            probe?.Release.TrySetResult();
            if (join is not null)
                await join.WaitAsync(TimeSpan.FromSeconds(5));
            await runtime.StopAsync(CancellationToken.None);
        }
        Assert.Equal(1, probe!.Calls);
        Assert.Equal(1, reportCount);
    }

    private sealed class OneWayLeaveProbe
    {
        public TaskCompletionSource Started { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource Release { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);
        public Exception Failure { get; } = new InvalidOperationException("Source leave failure.");
        public int Calls { get; private set; }

        public async ValueTask InvokeAsync(CancellationToken cancellationToken)
        {
            Calls++;
            Started.TrySetResult();
            await Release.Task.WaitAsync(cancellationToken);
            throw Failure;
        }
    }

    private sealed class OneWayLeaveUserSpot(IZLinkSpotContext context) : IZLinkSpot<ProbeActor>
    {
        public IZLinkSpotContext Context { get; } = context;
        public OneWayLeaveProbe Probe { get; } = new();
        public Exception? ClosingFailure { get; init; }
        public TaskCompletionSource<ZLinkSpotCloseReason> ClosingInvoked { get; } =
            new(TaskCreationOptions.RunContinuationsAsynchronously);

        public ValueTask OnClosingAsync(
            ZLinkSpotClosingContext closing,
            CancellationToken cancellationToken
        )
        {
            ClosingInvoked.SetResult(closing.Reason);
            return ClosingFailure is { } failure
                ? ValueTask.FromException(failure)
                : ValueTask.CompletedTask;
        }

        public ValueTask<ZLinkSpotActorJoinResult> OnActorJoinAsync(
            string actorId,
            ZLinkMessage request,
            CancellationToken cancellationToken
        ) => ValueTask.FromResult(ZLinkSpotActorJoinResult.Accept());

        public ValueTask OnJoinedActorAsync(
            ProbeActor actor,
            CancellationToken cancellationToken
        ) => ValueTask.CompletedTask;

        public ValueTask OnLeaveActorAsync(ProbeActor actor, CancellationToken cancellationToken) =>
            Probe.InvokeAsync(cancellationToken);
    }

    private sealed class OneWayLeaveEntrySpot(IZLinkEntrySpotContext context)
        : IZLinkEntrySpot<ProbeActor>
    {
        public IZLinkEntrySpotContext Context { get; } = context;
        public OneWayLeaveProbe Probe { get; } = new();

        public ValueTask<ZLinkActorCreateResponse> OnCreateActorAsync(
            ProbeActor actor,
            ZLinkMessage request,
            CancellationToken cancellationToken
        ) => ValueTask.FromResult(ZLinkActorCreateResponse.Accept());

        public ValueTask OnJoinedActorAsync(
            ProbeActor actor,
            CancellationToken cancellationToken
        ) => ValueTask.CompletedTask;

        public ValueTask OnLeaveActorAsync(ProbeActor actor, CancellationToken cancellationToken) =>
            Probe.InvokeAsync(cancellationToken);
    }
}
