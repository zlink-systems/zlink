using System.Text.Json;
using System.Text.Json.Nodes;
using Microsoft.Extensions.DependencyInjection;
using Zlink.Framework.AspNetCore;
using Zlink.Framework.LocationProvider;
using Zlink.Framework.Runtime.Actors;
using Zlink.Framework.Runtime.Locations;

namespace Zlink.Framework.UnitTests;

public sealed partial class ProviderLocationRepositoryAuthorityTests
{
    private const string V11AggregatePrefix = "zlink:v11:aggregate:";
    private const string V11AggregateRoot =
        V11AggregatePrefix + "00000000000040008000000000000001:1";
    private static readonly Guid V11AggregateId = Guid.Parse(
        "00000000-0000-4000-8000-000000000001"
    );
    private static readonly ZLinkAuthorityKey V11Actor =
        ZLinkActorAuthorityPayloadCodec.AuthorityKey("actor:staging-recovery");
    private const string V11ActorRow = "authority\0actor\0actor:staging-recovery";

    [Fact]
    public async Task ReclaimsAbandonedAggregateOnFirstUse()
    {
        var inner = new ZLinkInMemoryProviderLocationStore();
        var abandoned = await SeedRuntimeStagingAggregateAsync(inner);
        var fence = new ZLinkAggregateFence(abandoned.AggregateId, abandoned.AggregateGeneration);
        var repository = new ZLinkProviderLocationRepository(inner);
        Assert.Equal(
            ZLinkOwnerLeaseReleaseResult.Released,
            await repository.ReleaseOwnerLeaseAsync(abandoned.TargetOwner)
        );
        Assert.IsType<ZLinkAggregatePrepareResult.Conflict>(
            await repository.PrepareAggregateAsync(abandoned with { AggregateId = Guid.NewGuid() })
        );
        var row = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new(AggregatePrefix(fence)))
        );
        Assert.Equal("aborted", JsonNode.Parse(row.Value.Bytes.Span)!["state"]!.GetValue<string>());
        Assert.IsType<ZLinkStoreReadResult.Missing>(
            await inner.ReadAsync(new(InventoryPrefix(AggregatePrefix(fence)) + "root"))
        );
        Assert.DoesNotContain(
            await ScanKeysAsync(inner, AggregatePrefix(fence)),
            static key => key.Contains(":participant:", StringComparison.Ordinal)
        );
        Assert.Equal(
            ZLinkAggregateCommitResult.Stale,
            await repository.CommitAggregateAsync(fence)
        );
    }

    [Theory]
    [InlineData("staging")]
    [InlineData("rootOnly")]
    [InlineData("prepared")]
    [InlineData("concurrentPrepared")]
    [InlineData("committed")]
    [InlineData("cleaned")]
    [InlineData("aborted")]
    public async Task FormatMigrationSettlesV0341Aggregate(string state)
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, state == "concurrentPrepared" ? "prepared" : state);
        clock.Advance(TimeSpan.FromMinutes(2));
        var recovering = new ZLinkProviderLocationRepository(inner);
        if (state == "concurrentPrepared")
            await ConvertAlongsidePausedNodeAsync(inner, recovering);
        else
        {
            await using var host = ConversionHost(inner);
            await FrameworkHostedService(host).StartAsync(CancellationToken.None);
        }

        Assert.Equal("converted", await ReadCounterAsync(inner, new("zlink:v12:format")));
        Assert.Empty(await ScanKeysAsync(inner, V11AggregatePrefix));
        Assert.DoesNotContain(
            await ScanKeysAsync(inner, V11AggregateRoot),
            static key => key.Contains(":participant:", StringComparison.Ordinal)
        );
        Assert.Equal(
            ZLinkAggregateCommitResult.Stale,
            await recovering.CommitAggregateAsync(new(V11AggregateId, 1))
        );

        var committed = state is "committed" or "cleaned";
        var expectedRow = ReadV0341Rows(committed ? "cleaned" : "aborted")
            .Single(row => row.Key == V11ActorRow);
        var expected = JsonNode.Parse(expectedRow.Bytes)!;
        var snapshot = Assert
            .IsType<ZLinkAuthorityReadResult.Found>(await recovering.ReadAuthorityAsync(V11Actor))
            .Snapshot;
        Assert.Equal(expected["ownerId"]!.GetValue<string>(), snapshot.OwnerId);
        Assert.Equal(
            ulong.Parse(expected["objectGeneration"]!.GetValue<string>()),
            snapshot.ObjectGeneration
        );
        Assert.Equal(
            ulong.Parse(expected["authorityOwnerGeneration"]!.GetValue<string>()),
            snapshot.AuthorityOwnerGeneration
        );
        Assert.Equal(
            Convert.FromBase64String(expected["payload"]!.GetValue<string>()),
            snapshot.Payload.ToArray()
        );
        Assert.Equal(V11AggregateId, snapshot.Relocation?.RelocationId);
        var actualRow = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new(V11ActorRow))
        );
        var actual = JsonNode.Parse(actualRow.Value.Bytes.Span)!.AsObject();
        Assert.True(
            JsonNode.DeepEquals(
                expected["aggregate"]?["relocation"],
                actual["aggregate"]?["relocation"]
            )
        );
        if (state is "committed" or "prepared" or "concurrentPrepared" or "staging")
        {
            Assert.DoesNotContain("aggregateFence", actual.Select(pair => pair.Key));
            Assert.DoesNotContain("aggregateParticipantIndex", actual.Select(pair => pair.Key));
            Assert.DoesNotContain("aggregateExpectedStoreVersion", actual.Select(pair => pair.Key));
        }

        var nextOwner = await ClaimAsync(recovering, "next-owner");
        var nextDescriptor = Descriptor("next", nextOwner);
        await recovering.UpdateMeshNodeAsync(nextDescriptor, ZLinkLocationWriteIntent.NewClaim);
        var targetDescriptor = Descriptor("target", nextOwner);
        Assert.IsType<ZLinkStoreReadResult.Missing>(
            await inner.ReadAsync(new("zlink:v11:capacity:play:target"))
        );
        Assert.IsType<ZLinkStoreReadResult.Missing>(
            await inner.ReadAsync(CapacityKey(targetDescriptor, pending: true))
        );
        Assert.Equal(
            committed ? "3" : "2",
            await ReadCounterAsync(inner, CapacityKey(targetDescriptor))
        );

        var participant = new ZLinkAggregateParticipant(
            V11Actor,
            snapshot.StoreVersion,
            ZLinkAuthorityGenerationTransition.NewOwner,
            snapshot.Payload,
            new byte[] { 0x93 }
        );
        Assert.IsType<ZLinkAggregatePrepareResult.Prepared>(
            await recovering.PrepareAggregateAsync(
                AggregateRequest([participant], nextDescriptor, nextOwner)
            )
        );
    }

    private static async Task ConvertAlongsidePausedNodeAsync(
        IZLinkLocationStore inner,
        ZLinkProviderLocationRepository recovering
    )
    {
        await using var runtime = new ZLinkLocationRuntime(new(), recovering);
        var reachedAbort = new TaskCompletionSource(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        var resumeAbort = new TaskCompletionSource(
            TaskCreationOptions.RunContinuationsAsynchronously
        );
        var concurrentStore = new InspectAuthorityBatchLocationStore(inner)
        {
            Inspect = async request =>
            {
                if (
                    request
                        .Mutations.OfType<ZLinkStoreMutation.Put>()
                        .Any(put => put.Key.Value == V11AggregateRoot)
                )
                {
                    reachedAbort.TrySetResult();
                    await resumeAbort.Task;
                }
            },
        };
        using var deadline = new CancellationTokenSource(TimeSpan.FromSeconds(15));
        await using var concurrent = new ZLinkLocationRuntime(
            new(),
            new ZLinkProviderLocationRepository(concurrentStore)
        );
        var starting = concurrent
            .StartAsync(RoutingId.From("v12-concurrent"), deadline.Token)
            .AsTask();
        try
        {
            var first = await Task.WhenAny(reachedAbort.Task, starting).WaitAsync(deadline.Token);
            await first;
            Assert.Same(reachedAbort.Task, first);
            await runtime.StartAsync(RoutingId.From("v12-host"), deadline.Token);
        }
        finally
        {
            resumeAbort.TrySetResult();
        }
        await starting;
    }

    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task FormatMigrationLiveV11AggregateOwnerStopsStartupWithoutChangingStore(
        bool terminal
    )
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, terminal ? "aborted" : "rootOnly");
        var earlier = JsonNode.Parse(
            ReadV0341Rows("rootOnly").Single(row => row.Key == V11AggregateRoot).Bytes
        )!;
        var earlierId = Guid.Parse("00000000-0000-4000-8000-000000000000");
        earlier["header"]!["aggregateId"] = earlierId.ToString("D");
        earlier["header"]!["targetOwner"]!["ownerId"] = "expired-owner";
        await SeedCounterAsync(
            inner,
            new($"{V11AggregatePrefix}{earlierId:N}:1"),
            earlier.ToJsonString()
        );
        await AssertFormatMigrationLeavesRowsUnchangedAsync(inner, "target owner lease is live");
    }

    [Fact]
    public async Task FormatMigrationDamagedV11ParticipantStopsBeforeWriting()
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, "committed");
        clock.Advance(TimeSpan.FromMinutes(2));
        await inner.WriteAsync(
            new(
                [],
                [new ZLinkStoreMutation.Delete(new(V11AggregateRoot + ":participant:0:payload"))]
            )
        );
        await AssertFormatMigrationLeavesRowsUnchangedAsync(
            inner,
            "participant payload is missing"
        );
    }

    [Theory]
    [InlineData("prepared", 0)]
    [InlineData("committed", 0)]
    [InlineData("committed", 2)]
    [InlineData("cleaned", 0)]
    public async Task FormatMigrationReconcilesLostV11SettlementResponse(string state, int skip)
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, state);
        clock.Advance(TimeSpan.FromMinutes(2));
        var provider = new ApplyThenThrowLocationStore(inner)
        {
            ThrowAfterNextWrite = true,
            SkipWritesBeforeThrow = skip,
        };
        var repository = new ZLinkProviderLocationRepository(provider);
        await repository.EnsureStoreFormatAsync(CancellationToken.None);

        Assert.False(provider.ThrowAfterNextWrite);
        Assert.Empty(await ScanKeysAsync(inner, V11AggregatePrefix));
        Assert.Equal("converted", await ReadCounterAsync(inner, new("zlink:v12:format")));
        var rawAuthority = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new(V11ActorRow))
        );
        Assert.Null(JsonNode.Parse(rawAuthority.Value.Bytes.Span)!["aggregateFence"]);
        Assert.IsType<ZLinkStoreReadResult.Missing>(
            await inner.ReadAsync(
                CapacityKey(Descriptor("target", new("target-owner", 2)), pending: true)
            )
        );
    }

    [Fact]
    public async Task FormatMigrationSettlesV11PreparedAggregateWithoutCapacity()
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, "prepared");
        var root = JsonNode.Parse(
            ReadV0341Rows("prepared").Single(row => row.Key == V11AggregateRoot).Bytes
        )!;
        root["header"]!["capacity"]!["actors"] = 0;
        var targetCapacity = new ZLinkStoreKey("zlink:v11:capacity:play:target");
        Assert.IsType<ZLinkStoreWriteResult.Applied>(
            await inner.WriteAsync(
                new(
                    [],
                    [
                        new ZLinkStoreMutation.Put(
                            new(V11AggregateRoot),
                            JsonSerializer.SerializeToUtf8Bytes(root),
                            null
                        ),
                        new ZLinkStoreMutation.Delete(targetCapacity),
                    ]
                )
            )
        );
        clock.Advance(TimeSpan.FromMinutes(2));

        var repository = new ZLinkProviderLocationRepository(inner);
        await repository.EnsureStoreFormatAsync(CancellationToken.None);

        Assert.Equal("converted", await ReadCounterAsync(inner, new("zlink:v12:format")));
        Assert.Empty(await ScanKeysAsync(inner, V11AggregatePrefix));
        Assert.IsType<ZLinkStoreReadResult.Missing>(await inner.ReadAsync(targetCapacity));
        var authority = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new(V11ActorRow))
        );
        var record = JsonNode.Parse(authority.Value.Bytes.Span)!.AsObject();
        Assert.False(record.ContainsKey("aggregateFence"));
        Assert.False(record.ContainsKey("aggregateParticipantIndex"));
        Assert.False(record.ContainsKey("aggregateExpectedStoreVersion"));
    }

    [Fact]
    public async Task FormatMigrationResumesAfterV11PrepareIsAborted()
    {
        var clock = new ManualTimeProvider();
        var inner = new ZLinkInMemoryProviderLocationStore(clock);
        await SeedV0341RowsAsync(inner, clock, "prepared");
        clock.Advance(TimeSpan.FromMinutes(2));
        using var interrupted = new CancellationTokenSource();
        var provider = new InspectAuthorityBatchLocationStore(inner)
        {
            Inspect = request =>
            {
                if (
                    request
                        .Mutations.OfType<ZLinkStoreMutation.Put>()
                        .Any(put => put.Key.Value == V11ActorRow)
                )
                    interrupted.Cancel();
                return Task.CompletedTask;
            },
        };
        var first = new ZLinkProviderLocationRepository(provider);
        await Assert.ThrowsAnyAsync<OperationCanceledException>(async () =>
            await first.EnsureStoreFormatAsync(interrupted.Token)
        );

        var root = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new(V11AggregateRoot))
        );
        Assert.Equal(3, JsonNode.Parse(root.Value.Bytes.Span)!["status"]!.GetValue<int>());
        var capacity = Assert.IsType<ZLinkStoreReadResult.Found>(
            await inner.ReadAsync(new("zlink:v11:capacity:play:target"))
        );
        Assert.Equal(
            0,
            JsonNode.Parse(capacity.Value.Bytes.Span)!["pending"]!["actors"]!.GetValue<int>()
        );
        Assert.IsType<ZLinkStoreReadResult.Missing>(await inner.ReadAsync(new("zlink:v12:format")));

        var restarted = new ZLinkProviderLocationRepository(inner);
        await restarted.EnsureStoreFormatAsync(CancellationToken.None);
        Assert.Empty(await ScanKeysAsync(inner, V11AggregatePrefix));
        var authority = Assert.IsType<ZLinkAuthorityReadResult.Found>(
            await restarted.ReadAuthorityAsync(V11Actor)
        );
        Assert.Equal("source-owner", authority.Snapshot.OwnerId);
    }

    private static async Task AssertFormatMigrationLeavesRowsUnchangedAsync(
        IZLinkLocationStore inner,
        string expectedError
    )
    {
        var before = await SnapshotAsync(inner);
        await using (var host = ConversionHost(inner))
        {
            var error = await Assert.ThrowsAsync<ZLinkConfigurationException>(() =>
                FrameworkHostedService(host).StartAsync(CancellationToken.None)
            );
            Assert.Contains(expectedError, error.Message);
        }

        var after = await SnapshotAsync(inner);
        Assert.Equal(before.Select(pair => pair.Key), after.Select(pair => pair.Key));
        foreach (var (oldRow, newRow) in before.Zip(after))
        {
            Assert.Equal(oldRow.Value.Version, newRow.Value.Version);
            Assert.Equal(oldRow.Value.ExpiresAt, newRow.Value.ExpiresAt);
            Assert.Equal(oldRow.Value.Bytes.ToArray(), newRow.Value.Bytes.ToArray());
        }
    }

    private sealed record V0341Row(string Key, byte[] Bytes, DateTimeOffset? ExpiresAt);

    private static V0341Row[] ReadV0341Rows(string state)
    {
        using var stream =
            typeof(ProviderLocationRepositoryAuthorityTests).Assembly.GetManifestResourceStream(
                "v0341-aggregate-rows.json"
            )!;
        using var document = JsonDocument.Parse(stream);
        return document.RootElement.GetProperty(state).Deserialize<V0341Row[]>()!;
    }

    private static async Task SeedV0341RowsAsync(
        IZLinkLocationStore inner,
        TimeProvider clock,
        string state
    ) =>
        Assert.IsType<ZLinkStoreWriteResult.Applied>(
            await inner.WriteAsync(
                new(
                    [],
                    ReadV0341Rows(state)
                        .Select(row =>
                            (ZLinkStoreMutation)
                                new ZLinkStoreMutation.Put(
                                    new(row.Key),
                                    row.Bytes,
                                    row.ExpiresAt - clock.GetUtcNow()
                                )
                        )
                        .ToArray()
                )
            )
        );

    private static async Task<
        IReadOnlyList<KeyValuePair<ZLinkStoreKey, ZLinkStoreValue>>
    > SnapshotAsync(IZLinkLocationStore store)
    {
        var page = Assert
            .IsType<ZLinkStoreScanResult.Page>(await store.ScanAsync(new("", null, 1000)))
            .Value;
        Assert.Null(page.NextCursor);
        return page.Items.OrderBy(pair => pair.Key.Value, StringComparer.Ordinal).ToArray();
    }

    private static ServiceProvider ConversionHost(IZLinkLocationStore store)
    {
        var services = new ServiceCollection();
        services.AddZLinkFramework(options =>
        {
            options.DisableImplicitHandlerAutoRegistration();
            options.AddLocationStore(store);
            options.AddRouteMesh("format-migration").Listen("tcp://127.0.0.1:0").Objects().Server();
        });
        return services.BuildServiceProvider();
    }

    private static async Task<ZLinkAggregatePrepareRequest> SeedRuntimeStagingAggregateAsync(
        IZLinkLocationStore inner
    )
    {
        var provider = new ApplyThenThrowLocationStore(inner);
        var repository = new ZLinkProviderLocationRepository(provider);
        var sourceOwner = await ClaimAsync(repository, "source-owner");
        var targetOwner = await ClaimAsync(repository, "target-owner");
        var sourceDescriptor = Descriptor("source", sourceOwner);
        var targetDescriptor = Descriptor("target", targetOwner);
        _ = await repository.UpdateMeshNodeAsync(
            sourceDescriptor,
            ZLinkLocationWriteIntent.NewClaim
        );
        _ = await repository.UpdateMeshNodeAsync(
            targetDescriptor,
            ZLinkLocationWriteIntent.NewClaim
        );
        var create = Reservation("actor:staging-recovery", sourceDescriptor, sourceOwner);
        var reserved = Assert.IsType<ZLinkObjectReserveResult.Reserved>(
            await repository.ReserveAsync(create)
        );
        var created = Assert
            .IsType<ZLinkObjectCommitResult.Committed>(
                await repository.CommitAsync(reserved.Reservation, new byte[] { 0x91 })
            )
            .Snapshot;
        var participant = new ZLinkAggregateParticipant(
            create.Key,
            created.StoreVersion,
            ZLinkAuthorityGenerationTransition.NewOwner,
            new byte[] { 0x92 },
            new byte[] { 0x93 }
        );
        var abandoned = AggregateRequest([participant], targetDescriptor, targetOwner) with
        {
            AggregateId = Guid.Parse("00000000-0000-4000-8000-000000000001"),
        };
        provider.ThrowAfterNextWrite = true;
        // Interrupt after the inventory root is present and before the first authority marker.
        provider.SkipWritesBeforeThrow = 4;
        provider.BlockWritesAfterThrownResponse = true;
        var failure = await Assert.ThrowsAsync<ZLinkFrameworkException>(async () =>
            await repository.PrepareAggregateAsync(abandoned)
        );
        Assert.Equal(ZLinkFrameworkErrorKind.Unavailable, failure.Kind);
        Assert.IsType<IOException>(failure.InnerException);
        provider.BlockWrites = false;
        return abandoned;
    }
}
