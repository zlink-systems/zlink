using Microsoft.Extensions.DependencyInjection;
using Zlink.Framework.Runtime.Locations;

namespace Zlink.Framework.UnitTests.Runtime;

public sealed partial class RelocationBehaviorConformanceTests
{
    [Fact]
    public async Task ActorJoin_preparation_lifetime_starts_after_the_approval_callback()
    {
        await RunActorJoinPreparationExpiryAsync(expireBeforeRestore: false);
    }

    [Fact]
    public async Task ActorJoin_reports_unavailable_when_restore_arrives_after_preparation_expiry()
    {
        await RunActorJoinPreparationExpiryAsync(expireBeforeRestore: true);
    }

    private static async Task RunActorJoinPreparationExpiryAsync(bool expireBeforeRestore)
    {
        using var flowListener = Environment.GetEnvironmentVariable(
            RelocationBehaviorHost.FlowPathEnvironmentVariable
        )
            is { } flowPath
            ? new TestHostMessageFlowListener(flowPath)
            : null;
        var clock = new ControllableTimeProvider();
        var releaseCapture = new TaskCompletionSource(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        var actorId = $"preparation-expiry-{Guid.NewGuid():N}";
        var trace = new RelocationBehaviorTrace
        {
            ActorId = actorId,
            SourceActorCaptureGate = releaseCapture.Task,
            ExpectedJoinAccepted = null,
        };
        trace.ReleaseJoinHandler.SetResult();
        trace.ReleaseTargetLifecycle.SetResult();
        trace.ReleaseSourceLeave.SetResult();
        var store = new RecordingLocationStore(new ZLinkInMemoryProviderLocationStore(), trace);
        var roots = new SynchronizedRelocationStore();
        await using var source = await RelocationBehaviorHost.StartAsync(
            "source",
            trace,
            store,
            roots,
            registerTargetSpot: false
        );
        var created = Assert.IsType<ZLinkActorCreateResult.Created>(
            await source
                .Services.GetRequiredService<IZLinkActorManager>()
                .GetOrCreate(actorId, RelocationBehaviorHost.ActorType)
                .InMesh(RelocationBehaviorHost.MeshName)
                .Request(new BehaviorCreate(7))
                .Async()
        );
        trace.SourceNodeRid = created.Actor.NodeRid;
        trace.SourceObjectGeneration = created.Actor.ObjectGeneration;
        await using var target = await RelocationBehaviorHost.StartAsync(
            "target",
            trace,
            store,
            roots,
            registerTargetSpot: true,
            timeProvider: clock,
            locationTimeProvider: TimeProvider.System
        );
        trace.TargetNodeRid = target.LocalNodeRid;
        var preparationTimeout = target.Runtime.Registration.DefaultRequestTimeout;
        if (!expireBeforeRestore)
            trace.BeforeTargetAdmissionReply = () =>
            {
                clock.Advance(preparationTimeout * 0.75);
                return ValueTask.CompletedTask;
            };

        await WaitUntilAsync(() =>
            new[] { source, target }.All(host =>
                host.Runtime.GetMeshNodeRuntime(RelocationBehaviorHost.MeshName)
                    .Node.Status()
                    .ActivePeerCount == 1
            )
        );
        var spot = await target
            .Services.GetRequiredService<IZLinkSpotManager>()
            .GetOrCreate($"{actorId}-spot", RelocationBehaviorHost.SpotType)
            .InMesh(RelocationBehaviorHost.MeshName)
            .Async();
        Assert.Equal(target.LocalNodeRid, spot.Spot.NodeRid);

        try
        {
            await source
                .Services.GetRequiredService<IZLinkActorClient>()
                .RequestToActor(actorId, new BeginBehaviorJoin(spot.Spot.SpotId))
                .Async<BehaviorAck>();
            // Source capture starts after the Accepted reply and precedes Restore submission.
            await trace.WaitAsync("sourceStateCapturing");
            Assert.Contains("targetAdmissionReplied", trace.Events);
            using var wait = new CancellationTokenSource(TimeSpan.FromSeconds(5));
            var drained = target.Runtime.WaitForAcceptedActorHandoffsAsync(wait.Token);
            Assert.False(drained.IsCompleted);

            if (expireBeforeRestore)
            {
                clock.AdvanceMonotonic(preparationTimeout);
                // Wait for the timer to remove the admission before sending Restore.
                await drained;
            }
            else
            {
                clock.AdvanceMonotonic(preparationTimeout * 0.5);
            }

            releaseCapture.SetResult();
            await trace.WaitAsync("publicJoinCompleted");
            var completion = Assert.Single(trace.JoinCompletions);
            if (expireBeforeRestore)
            {
                Assert.Equal("source", completion.Node);
                var failed = Assert.IsType<ZLinkActorJoinCompletion.Failed>(completion.Completion);
                Assert.Equal(ZLinkFrameworkErrorKind.Unavailable, failed.Kind);
                Assert.DoesNotContain("targetStateRestoring", trace.Events);
                Assert.False(trace.HasTargetAuthorityMutation);
            }
            else
            {
                Assert.IsType<ZLinkActorJoinCompletion.Accepted>(completion.Completion);
                Assert.Equal("target", completion.Node);
                Assert.Contains("targetStateRestored", trace.Events);
            }
        }
        finally
        {
            releaseCapture.TrySetResult();
        }
    }
}
