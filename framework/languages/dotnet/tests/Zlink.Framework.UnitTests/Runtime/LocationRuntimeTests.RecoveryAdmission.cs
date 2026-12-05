using Zlink.Framework.LocationProvider;
using Zlink.Framework.Runtime.Actors;
using Zlink.Framework.Runtime.Locations;

namespace Zlink.Framework.UnitTests;

public sealed partial class LocationRuntimeTests
{
    [Fact]
    public async Task Recovery_PublishesOpenAdmissionWithClearedOutage()
    {
        var time = new ControllableTimeProvider();
        var store = new OutageLeaseStore(new ZLinkInMemoryLocationStore(time));
        var options = new ZLinkLocationOptions { StoreOutageRetention = true };
        await using var locations = new ZLinkLocationRuntime(options, store, time);
        locations.SubmitRecoveryDescriptorsAsync = _ =>
            ValueTask.FromResult<IReadOnlyDictionary<ZLinkMeshNodeDescriptorKey, Task<bool>>>(
                new Dictionary<ZLinkMeshNodeDescriptorKey, Task<bool>>()
            );

        Assert.True(await locations.RenewOwnerLeaseOnceAsync());
        store.Fail = true;
        Assert.False(await locations.RenewOwnerLeaseOnceAsync());
        Assert.NotNull(locations.GetHealthSnapshot().StoreOutage);

        time.Advance(options.OwnerLeaseTtl + options.OwnerLeaseFencingMargin);
        Assert.False(locations.GetHealthSnapshot().AdmissionOpen);

        // Capture the first reader-visible snapshot after the outage is cleared.
        bool? admissionAtRecovery = null;
        ObserveFirstClearedOutage(
            locations,
            time,
            health => admissionAtRecovery = health.AdmissionOpen
        );
        store.Fail = false;
        Assert.True(await locations.RenewOwnerLeaseOnceAsync());

        Assert.True(admissionAtRecovery);
        Assert.Null(locations.GetHealthSnapshot().StoreOutage);
    }

    [Fact]
    public Task Recovery_PublicationPreservesAcceptedActorWork() =>
        VerifyRecoveryBoundary(
            ZLinkUserSpotExecutionMode.SpotWide,
            3,
            false,
            0,
            forceRecoveryPublication: true
        );

    private static void ObserveFirstClearedOutage(
        ZLinkLocationRuntime locations,
        ControllableTimeProvider time,
        Action<ZLinkLocationRuntimeHealth> observe
    )
    {
        var observed = 0;
        void Observe()
        {
            if (
                locations.GetHealthSnapshot() is { StoreOutage: null } health
                && Interlocked.Exchange(ref observed, 1) == 0
            )
                observe(health);
        }

        time.TimestampRead = Observe;
        time.TimerChanging = Observe;
    }

    private sealed class RecoveryPublicationOrder
    {
        private readonly TaskCompletionSource<bool> _otherPublication = new(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        private readonly TaskCompletionSource _finishPublication = new(
            TaskCreationOptions.RunContinuationsAsynchronously
        );

        internal RecoveryPublicationOrder(
            ZLinkLocationRuntime locations,
            ControllableTimeProvider time,
            ZLinkActorRuntimeState actor
        )
        {
            var published = new TaskCompletionSource(
                TaskCreationOptions.RunContinuationsAsynchronously
            );
            var submitDescriptors = locations.SubmitRecoveryDescriptorsAsync!;
            locations.SubmitRecoveryDescriptorsAsync = async ct =>
            {
                var confirmations = await submitDescriptors(ct);
                return new Dictionary<ZLinkMeshNodeDescriptorKey, Task<bool>>(confirmations)
                {
                    [new ZLinkMeshNodeDescriptorKey("other-mesh", confirmations.Keys.First().Rid)] =
                        _otherPublication.Task,
                };
            };
            var mailbox = actor._dispatchMailbox;
            var statusProvider = mailbox.ExecutionAllowed!;
            var selectedThread = 0;
            mailbox._queue.ConsumerSelected = () =>
            {
                mailbox._queue.ConsumerSelected = null;
                Volatile.Write(ref selectedThread, Environment.CurrentManagedThreadId);
            };
            mailbox.ExecutionAllowed = () =>
            {
                var status = statusProvider();
                if (Volatile.Read(ref selectedThread) == Environment.CurrentManagedThreadId)
                {
                    Volatile.Write(ref selectedThread, 0);
                    Console.WriteLine($"Actor mailbox invocation status: {status}");
                    _otherPublication.TrySetResult(true);
                    Assert.True(published.Task.Wait(TimeSpan.FromSeconds(5)));
                }
                return status;
            };
            ObserveFirstClearedOutage(
                locations,
                time,
                health =>
                {
                    Console.WriteLine(
                        $"Outage cleared with AdmissionOpen={health.AdmissionOpen}, actor status: {actor.ExecutionStatus}"
                    );
                    published.TrySetResult();
                    Assert.True(_finishPublication.Task.Wait(TimeSpan.FromSeconds(5)));
                }
            );
        }

        internal void Release()
        {
            _otherPublication.TrySetResult(true);
            _finishPublication.TrySetResult();
        }
    }
}
