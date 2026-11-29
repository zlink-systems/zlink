using Zlink.Framework.LocationProvider;
using Zlink.Framework.Runtime.Locations;

namespace Zlink.Framework.UnitTests;

public sealed partial class ProviderLocationRepositoryAuthorityTests
{
    public enum PrepareWrite
    {
        Claim,
        Participant,
        Publish,
    }

    [Theory]
    [InlineData(PrepareWrite.Claim)]
    [InlineData(PrepareWrite.Participant)]
    [InlineData(PrepareWrite.Publish)]
    public async Task AggregatePrepareReconciliationClassifiesLinkedDeadlineCancellation(
        PrepareWrite phase
    )
    {
        var (inner, _, request) = await SeedInventoryFixtureAsync(1);
        var time = new ControllableTimeProvider();
        using var caller = new CancellationTokenSource();
        var inspect = new InspectAuthorityBatchLocationStore(inner);
        var provider = new ApplyThenThrowLocationStore(inspect);
        var aggregateKey = new ZLinkStoreKey(
            AggregatePrefix(
                new ZLinkAggregateFence(request.AggregateId, request.AggregateGeneration)
            )
        );
        var timeout = TimeSpan.FromSeconds(5);
        var deadlineScheduled = false;
        OperationCanceledException? providerCancellation = null;
        var reconciliationReads = 0;
        inspect.Inspect = write =>
        {
            if (!IsPrepareWrite(write, aggregateKey, phase))
                return Task.CompletedTask;

            provider.ThrowAfterNextWrite = true;
            inspect.Inspect = null;
            inspect.BeforeRead = async (key, token) =>
            {
                var isConfirmation = phase switch
                {
                    PrepareWrite.Claim => key == aggregateKey,
                    PrepareWrite.Participant => key.Value.Contains(
                        ":participant:",
                        StringComparison.Ordinal
                    ),
                    _ => key.Value.Contains(":inventory:", StringComparison.Ordinal),
                };
                if (!isConfirmation && key != aggregateKey)
                    return;
                reconciliationReads++;
                if (reconciliationReads > (phase == PrepareWrite.Publish ? 2 : 1))
                    throw new IOException("The original reconciliation did not finish.");

                if (!isConfirmation)
                {
                    time.AdvanceMonotonic(TimeSpan.FromSeconds(4));
                    return;
                }

                using var linked = CancellationTokenSource.CreateLinkedTokenSource(token);
                var remaining = phase == PrepareWrite.Publish ? TimeSpan.FromSeconds(1) : timeout;
                deadlineScheduled = time.HasTimerDueIn(remaining);
                time.AdvanceMonotonic(remaining);
                if (!linked.IsCancellationRequested)
                    await Task.Delay(Timeout.InfiniteTimeSpan, linked.Token);
                providerCancellation = new OperationCanceledException(linked.Token);
                throw providerCancellation;
            };
            return Task.CompletedTask;
        };

        var repository = new ZLinkProviderLocationRepository(provider, time);
        var failure = await Assert.ThrowsAsync<ZLinkFrameworkException>(async () =>
            await repository
                .PrepareAggregateAsync(request, caller.Token)
                .AsTask()
                .WaitAsync(TimeSpan.FromSeconds(15))
        );
        Assert.Equal(ZLinkFrameworkErrorKind.Unavailable, failure.Kind);
        Assert.NotNull(providerCancellation);
        Assert.Same(providerCancellation, failure.InnerException);
        Assert.True(deadlineScheduled);
        Assert.False(caller.IsCancellationRequested);
        Assert.Equal(phase == PrepareWrite.Publish ? 2 : 1, reconciliationReads);
    }

    [Theory]
    [InlineData(PrepareWrite.Claim)]
    [InlineData(PrepareWrite.Participant)]
    [InlineData(PrepareWrite.Publish)]
    public async Task AggregatePrepareReconciliationPreservesCallerCancellation(PrepareWrite phase)
    {
        var (inner, _, request) = await SeedInventoryFixtureAsync(1);
        var time = new ControllableTimeProvider();
        using var caller = new CancellationTokenSource();
        var inspect = new InspectAuthorityBatchLocationStore(inner);
        var repository = new ZLinkProviderLocationRepository(inspect, time);
        var aggregateKey = new ZLinkStoreKey(
            AggregatePrefix(
                new ZLinkAggregateFence(request.AggregateId, request.AggregateGeneration)
            )
        );
        if (phase == PrepareWrite.Publish)
        {
            Assert.IsType<ZLinkAggregatePrepareResult.Prepared>(
                await repository.PrepareAggregateAsync(request)
            );
            inspect.BeforeRead = (key, _) =>
            {
                if (key.Value.Contains(":inventory:", StringComparison.Ordinal))
                    caller.Cancel();
                return Task.CompletedTask;
            };
        }
        else
        {
            inspect.Inspect = write =>
            {
                if (IsPrepareWrite(write, aggregateKey, phase))
                {
                    if (phase == PrepareWrite.Participant)
                        inspect.BeforeRead = (key, _) =>
                            key == aggregateKey
                                ? Task.FromException(
                                    new IOException("The provider is unavailable.")
                                )
                                : Task.CompletedTask;
                    caller.Cancel();
                }
                return Task.CompletedTask;
            };
        }
        var failure = await Assert.ThrowsAnyAsync<OperationCanceledException>(async () =>
            await repository
                .PrepareAggregateAsync(request, caller.Token)
                .AsTask()
                .WaitAsync(TimeSpan.FromSeconds(15))
        );
        Assert.Equal(caller.Token, failure.CancellationToken);
    }

    [Fact]
    public async Task AggregatePrepareReportsInternalDeadlineWithCauseWhenReplyIsLost()
    {
        var (inner, _, request) = await SeedInventoryFixtureAsync(1);
        var time = new ControllableTimeProvider();
        var readStarted = new TaskCompletionSource(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        var releaseRead = new TaskCompletionSource(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        var inspect = new InspectAuthorityBatchLocationStore(inner);
        var provider = new ApplyThenThrowLocationStore(inspect);
        var aggregateKey = new ZLinkStoreKey(
            AggregatePrefix(
                new ZLinkAggregateFence(request.AggregateId, request.AggregateGeneration)
            )
        );
        inspect.Inspect = write =>
        {
            if (
                write
                    .Conditions.OfType<ZLinkStoreCondition.Version>()
                    .Any(condition => condition.Key == aggregateKey)
                && write
                    .Mutations.OfType<ZLinkStoreMutation.Put>()
                    .Any(put => put.Key == aggregateKey)
            )
            {
                provider.ThrowAfterNextWrite = true;
                inspect.BeforeRead = (key, _) =>
                {
                    if (key != aggregateKey)
                        return Task.CompletedTask;
                    if (readStarted.TrySetResult())
                        return releaseRead.Task;
                    throw new IOException("The provider is unavailable.");
                };
            }
            return Task.CompletedTask;
        };

        var repository = new ZLinkProviderLocationRepository(provider, time);
        var prepare = repository.PrepareAggregateAsync(request).AsTask();
        var testLimit = TimeSpan.FromSeconds(15);

        try
        {
            await readStarted.Task.WaitAsync(testLimit);
            var timeout = TimeSpan.FromSeconds(5);
            var deadlineScheduled = time.HasTimerDueIn(timeout);
            time.AdvanceMonotonic(timeout);

            var failure = await Assert.ThrowsAsync<ZLinkFrameworkException>(async () =>
                await prepare.WaitAsync(testLimit)
            );
            Assert.Equal(ZLinkFrameworkErrorKind.Unavailable, failure.Kind);
            var cause = Assert.IsAssignableFrom<OperationCanceledException>(failure.InnerException);
            Assert.True(cause.CancellationToken.IsCancellationRequested);
            Assert.True(deadlineScheduled);
        }
        finally
        {
            releaseRead.TrySetResult();
        }
    }

    private static bool IsPrepareWrite(
        ZLinkStoreWriteRequest write,
        ZLinkStoreKey aggregateKey,
        PrepareWrite phase
    ) =>
        phase switch
        {
            PrepareWrite.Claim => write
                .Conditions.OfType<ZLinkStoreCondition.Missing>()
                .Any(condition => condition.Key == aggregateKey),
            PrepareWrite.Participant => write
                .Mutations.OfType<ZLinkStoreMutation.Put>()
                .Any(put => put.Key.Value.Contains(":participant:", StringComparison.Ordinal)),
            _ => write
                .Conditions.OfType<ZLinkStoreCondition.Version>()
                .Any(condition => condition.Key == aggregateKey)
                && write
                    .Mutations.OfType<ZLinkStoreMutation.Put>()
                    .Any(put => put.Key == aggregateKey),
        };
}
