using Zlink.NetworkSync.Simulation;

namespace Zlink.NetworkSync.Server;

/// <summary>Configures the simulation and rewind behavior for a network sync match.</summary>
public sealed class NetworkSyncMatchBuilder
{
    private readonly long _timestampFrequency;
    private readonly SimulationSettings _defaults = new();
    private int _configured;
    private int _tickRate;
    private int _snapshotRate;
    private TimeSpan? _wakeupBudget;
    private TimeSpan? _maxInterpolationDelay;
    internal const RewindFailurePolicy DefaultRewindFailurePolicy = global::Zlink.NetworkSync.Server.RewindFailurePolicy.Current;
    private RewindFailurePolicy _rewindFailurePolicy = DefaultRewindFailurePolicy;
    private object? _rewindHistory;

    internal NetworkSyncMatchBuilder(long timestampFrequency)
    {
        _timestampFrequency = timestampFrequency;
        _tickRate = _defaults.TickRate;
        _snapshotRate = _defaults.SnapshotRate;
    }

    /// <summary>Sets the simulation tick rate.</summary>
    public NetworkSyncMatchBuilder TickRate(int value)
    {
        SetOnce(1, nameof(TickRate));
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(value);
        ArgumentOutOfRangeException.ThrowIfGreaterThan(value, 1_000_000);
        ArgumentOutOfRangeException.ThrowIfGreaterThan((long)value, _timestampFrequency);
        _tickRate = value;
        return this;
    }

    /// <summary>Sets the snapshot rate.</summary>
    public NetworkSyncMatchBuilder SnapshotRate(int value)
    {
        SetOnce(2, nameof(SnapshotRate));
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(value);
        _snapshotRate = value;
        return this;
    }

    /// <summary>Sets the maximum time spent processing one timer wakeup.</summary>
    public NetworkSyncMatchBuilder WakeupBudget(TimeSpan value)
    {
        SetOnce(4, nameof(WakeupBudget));
        if (value <= TimeSpan.Zero)
            throw new ArgumentOutOfRangeException(nameof(value));
        _wakeupBudget = value;
        return this;
    }

    /// <summary>Sets the maximum interpolation delay used for rewind validation.</summary>
    public NetworkSyncMatchBuilder MaxInterpolationDelay(TimeSpan value)
    {
        SetOnce(8, nameof(MaxInterpolationDelay));
        if (value <= TimeSpan.Zero)
            throw new ArgumentOutOfRangeException(nameof(value));
        _maxInterpolationDelay = value;
        return this;
    }

    /// <summary>Sets the action view policy when rewind validation fails.</summary>
    public NetworkSyncMatchBuilder RewindFailurePolicy(RewindFailurePolicy value)
    {
        SetOnce(16, nameof(RewindFailurePolicy));
        if (!Enum.IsDefined(value))
            throw new ArgumentOutOfRangeException(nameof(value));
        _rewindFailurePolicy = value;
        return this;
    }

    /// <summary>Registers the game state captured after each simulation tick for action rewind queries.</summary>
    public NetworkSyncRewindHistory<TRewind> RewindHistory<TRewind>(Func<TRewind> capture)
    {
        ArgumentNullException.ThrowIfNull(capture);
        SetOnce(32, nameof(RewindHistory));
        var history = new NetworkSyncRewindHistory<TRewind>(capture);
        _rewindHistory = history;
        return history;
    }

    internal SimulationSettings BuildSettings() => _defaults with
    {
        TickRate = _tickRate,
        SnapshotRate = _snapshotRate,
        WakeupBudget = _wakeupBudget,
    };

    /// <summary>Default: three snapshot intervals (two for interpolation, one for jitter; 01-network-sync §7.2, §9).</summary>
    internal TimeSpan BuildMaxInterpolationDelay() =>
        _maxInterpolationDelay ?? TimeSpan.FromSeconds(3d / _snapshotRate);

    internal RewindFailurePolicy BuildRewindFailurePolicy() => _rewindFailurePolicy;

    internal object? BuildRewindHistory() => _rewindHistory;

    internal void InitializeRewindHistory(int tickRate, TimeSpan maxInterpolationDelay) =>
        (_rewindHistory as INetworkSyncRewindHistory)?.Initialize(
            RewindValidator.HistoryCapacity(tickRate, maxInterpolationDelay));

    private void SetOnce(int bit, string name)
    {
        if ((_configured & bit) != 0)
            throw new InvalidOperationException($"Network sync match option '{name}' is already configured.");
        _configured |= bit;
    }
}

internal interface INetworkSyncRewindHistory
{
    void Initialize(int capacity);
    void Capture(long tick);
    void ResetEpoch();
}
