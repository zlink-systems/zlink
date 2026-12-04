using Microsoft.Extensions.DependencyInjection;
using Microsoft.Extensions.Logging;
using Zlink.Framework.Contracts.Locations;
using Zlink.Framework.Runtime.Actors;
using Zlink.Framework.Runtime.Backend.Contracts;
using Zlink.Framework.Runtime.Spots;

namespace Zlink.Framework.UnitTests.Runtime;

public sealed partial class EntrySpotActorDispatchTests
{
    [Fact]
    public Task RejectedSuccessorSealPreservesSourceLeaveCallback() =>
        AssertSourceLeaveSupersessionAsync(successorSeals: false, sendLateCommand: false);

    [Fact]
    public Task SuccessfulSuccessorSealPreservesSourceLeaveCallback() =>
        AssertSourceLeaveSupersessionAsync(successorSeals: true, sendLateCommand: false);

    [Fact]
    public Task SuccessfulSuccessorSealRejectsLateSourceLeave() =>
        AssertSourceLeaveSupersessionAsync(successorSeals: true, sendLateCommand: true);

    private static async Task AssertSourceLeaveSupersessionAsync(
        bool successorSeals,
        bool sendLateCommand
    )
    {
        var log = new SourceLeaveLogger();
        await using var services = new ServiceCollection()
            .AddLogging(builder => builder.AddProvider(log))
            .BuildServiceProvider();
        var clock = new ControllableTimeProvider();
        var runtime = CreateSourceNoticeRuntime(services, clock);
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
        var spot = new SourceLeaveProbeSpot(activation);
        activation.AttachSpot(spot);
        await activation.BindDescriptorsAsync(CancellationToken.None);
        var sourceRef = new ZLinkBackendActorRef(RoutingId.From("source-node"), "actor-a", 1);
        var actor = RegisterProbeActor(runtime, sourceRef);
        var state = runtime.GetOrCreateActorState(sourceRef.ActorId);
        activation.StageRelocatedPerActorMember(actor, state);
        activation.PublishRelocatedPerActorMember(actor, state);

        var previous = SourceNotice() with
        {
            ActorRef = new(new(sourceRef.ActorId), new(sourceRef.Generation)),
            PreviousMembership = new(new(new(activation.SpotId), new(activation.ObjectGeneration))),
            Actor = actor,
            UserSpot = activation,
        };
        var sessions = runtime._actorSessionManager;
        var registry = sessions._actorSessions;
        var targetRef = new ZLinkBackendActorRef(
            previous.TargetNodeRid,
            sourceRef.ActorId,
            sourceRef.Generation
        );
        state.BindNativeActorRef(targetRef);
        state.Handoff.BeginCapture();
        await SealSourceLeaveForTestAsync(sessions, state.Handoff, previous);
        _ = state.Handoff.FreezeCaptureCommitBoundary();
        _ = state.Handoff.CutoverCaptureToMessageFollow(
            0,
            sourceRef,
            targetRef,
            "mesh",
            1,
            previous.TargetNodeGeneration,
            1,
            2,
            1,
            2,
            TimeSpan.FromSeconds(1)
        );

        var command = SourceCommand(previous);
        Assert.Equal(
            (true, null),
            await registry.ReceiveSourceMembershipNoticeAsync(
                previous.TargetNodeRid,
                previous.TargetNodeGeneration,
                command
            )
        );
        Assert.Equal(0, spot.LeaveCount);

        var successor = previous with { PreviousAuthorityOwnerGeneration = 2 };
        Assert.Equal(previous.Key, successor.Key);
        var successorHandoff = new ZLinkActorHandoffState(sourceRef.ActorId, clock);
        if (successorSeals)
        {
            successorHandoff.BeginCapture();
            await SealSourceLeaveForTestAsync(sessions, successorHandoff, successor);
        }
        else
        {
            await Assert.ThrowsAsync<InvalidOperationException>(() =>
                SealSourceLeaveForTestAsync(sessions, successorHandoff, successor)
            );
        }

        if (sendLateCommand)
        {
            Assert.Equal(
                (false, null),
                await registry.ReceiveSourceMembershipNoticeAsync(
                    previous.TargetNodeRid,
                    previous.TargetNodeGeneration,
                    command
                )
            );
        }
        Assert.Equal(0, spot.LeaveCount);

        await sessions.ConfirmSourceMembershipCommitAsync(previous);
        await sessions.FinalizeMigratedSourceAsync(state, sourceRef);
        await sessions.ConfirmSourceMembershipCommitAsync(previous);
        await activation._serial.ExecuteLifecycleAsync(
            (_, _) => ValueTask.CompletedTask,
            CancellationToken.None
        );
        Assert.Equal(1, spot.LeaveCount);
        Assert.Equal(successorSeals ? 1 : 0, await registry.CountSourceMembershipNoticesAsync());
        Assert.Equal(
            (false, null),
            await registry.ReceiveSourceMembershipNoticeAsync(
                previous.TargetNodeRid,
                previous.TargetNodeGeneration,
                command
            )
        );
        await registry.ResetGenerationAsync();
    }

    private static Task SealSourceLeaveForTestAsync(
        ZLinkActorSessionManager sessions,
        ZLinkActorHandoffState handoff,
        ZLinkActorSessionRegistry.SourceMembershipNotice notice
    ) =>
        sessions
            .SealSourceMembershipNoticeAsync(notice, handoff, new SourceRetirementReservation())
            .AsTask();
}
