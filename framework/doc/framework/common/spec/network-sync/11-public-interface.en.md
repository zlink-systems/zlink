---
title: "Public interface"
---

[Network sync table of contents](README.en.md) · [Previous: 10. Techniques and coverage](10-techniques-and-coverage.en.md)

# Public interface

> This document defines the signature, call timing, return value, and errors of the public declarations that a game uses directly from the server plugin and the Unity connector. The rules of each behavior are owned by the corresponding document; this document defines only the names and shapes through which the game reaches those rules. The techniques that [Techniques and coverage](10-techniques-and-coverage.en.md) marks "Required" are not implemented yet, so they have no public interface.

## 1. Scope and namespaces

- The public declarations of the server plugin are in the namespaces `Zlink.NetworkSync.Server` and `Zlink.NetworkSync.Simulation`. The validation result types (`NetworkSyncActionValidation`, `NetworkSyncActionValidationStatus`) and the policy enums (`NetworkSyncOverloadPolicy`, `NetworkSyncLateActionPolicy`) are in `Zlink.NetworkSync.Simulation`, and the rest are in `Zlink.NetworkSync.Server`.
- The public declarations of the Unity connector (client) are in the namespace `Zlink.NetworkSync`.
- Types and members that are not in this document (the wire v1 packet classes, the tick core, the clock, and the sample storage structures) are not public interface. The game does not use them directly. [wire v1](../../../../../../plugins/network-sync/protocol/README.md) owns wire v1.
- Code examples are C#.

## 2. Server: match Spot

The game creates a match Spot by inheriting `NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState>`.

```csharp
public abstract class NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState> : IZLinkSpot<TActor>
    where TSpot : NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState>
    where TActor : class, IZLinkActor
{
    protected NetworkSyncSpot(IZLinkSpotContext context, ILogger logger);

    public IZLinkSpotContext Context { get; }

    protected virtual void ConfigureMatch(NetworkSyncMatchBuilder match);
    protected virtual ValueTask OnMatchInitializeAsync(CancellationToken ct);
    protected abstract ValueTask<ZLinkSpotActorJoinResult> AdmitPlayerAsync(
        string actorId, ZLinkMessage request, CancellationToken ct);
    protected virtual ValueTask OnPlayerJoinedAsync(TActor actor, CancellationToken ct);
    protected virtual ValueTask OnPlayerLeftAsync(TActor actor, CancellationToken ct);
    protected virtual ValueTask OnPlayerDisconnectedAsync(TActor actor, CancellationToken ct);
    protected virtual ValueTask OnMatchClosingAsync(ZLinkSpotClosingContext context, CancellationToken ct);
    protected abstract TInput GetMissingInput(string actorId);
    protected abstract void Step(long epoch, long tick, NetworkSyncInputs<TInput, TAction> inputs);
    protected abstract TState CaptureSnapshot();
}
```

- Type arguments: `TSpot` is the Spot the game creates by inheriting, `TActor` is the game's Actor type, `TInput` is the input sent every tick, `TAction` is a one-shot action, and `TState` is the full state carried in a snapshot. The three types are serialized as wire v1 JSON.
- Registration: register the match Spot with SpotWide execution and disable relocation. The plugin does not check this ([Tick loop §5](04-tick-loop.en.md#5-spot-registration)).
- The constructor takes the `IZLinkSpotContext` and the logger that the Framework passes. Through `Context`, the game uses the Spot identifier (`SpotId`), timers, handler registration, and closing. `SpotId` is the `match_id` of wire v1.

### 2.1 Callback timing and contract

Every callback runs one at a time on the Spot handler queue. A callback may change game state.

- `ConfigureMatch(match)`: called once in the Spot configuration step (`IZLinkSpot.Configure`), right after the input and ping handlers are registered. The default implementation does nothing. Builder options and the `RewindHistory` registration are made only here (§3). An exception is passed through as is.
- `OnMatchInitializeAsync(ct)`: called once at Spot initialization, before the match timeline is created and the `network-sync-tick` timer is registered. The default implementation completes immediately.
- `AdmitPlayerAsync(actorId, request, ct)`: called for each join request of a player. It returns `ZLinkSpotActorJoinResult.Accept()` or `Reject()`. The game must implement this callback.
- `OnPlayerJoinedAsync(actor, ct)`: called after the join is accepted and the player has entered the match.
- `OnPlayerLeftAsync(actor, ct)`: called after the player has left the match. The server clears that player's input record and snapshot receive state ([Reconnect §3](08-reconnect.en.md#3-when-leaving-a-match-and-rejoining)).
- `OnPlayerDisconnectedAsync(actor, ct)`: called when the Framework reports that the player's connection closed. If a new connection binds to the same Actor first, the disconnect of the old connection is not reported. The game decides in this callback the time policy for pausing or removing the player. The plugin keeps no timer ([Reconnect §1](08-reconnect.en.md#1-while-disconnected)).
- `OnMatchClosingAsync(context, ct)`: called when the Spot closes. The server cleans up all receivers before this callback.
- `GetMissingInput(actorId)`: returns the value to use as the input of a tick when a player has no input and there is no previous input to hold. [Input and snapshot §3](05-input-and-snapshot.en.md#3-deciding-the-input-used-for-a-tick) owns the rule.
- `Step(epoch, tick, inputs)`: runs one simulation tick. It is a synchronous call and does not wait inside ([Tick loop §4](04-tick-loop.en.md#4-simulation-calls)). `epoch` and `tick` are the timeline numbers the server counts. `inputs` is valid only during this call (§4).
- `CaptureSnapshot()`: called once when it is time to send a snapshot and there is at least one receiver, and the same value goes to all receivers. The value must be immutable after capture. It returns the full state. Delta and per-receiver filtering are not in the public interface ([Techniques and coverage §5](10-techniques-and-coverage.en.md#5-techniques-not-implemented-and-start-conditions)).
- Errors: when an unhandled exception occurs during tick processing such as `Step` or `CaptureSnapshot`, the server requests the Spot to close and rethrows the exception. It does not wait for the close to finish ([Tick loop §1](04-tick-loop.en.md#1-ownership-of-the-tick-number)).

## 3. Server: match builder

The `NetworkSyncMatchBuilder` that `ConfigureMatch` receives sets the match options. Every method returns the builder itself, so calls can be chained. An option that is not called uses its default. The game cannot create the builder.

```csharp
public sealed class NetworkSyncMatchBuilder
{
    public NetworkSyncMatchBuilder TickRate(int value);
    public NetworkSyncMatchBuilder SnapshotRate(int value);
    public NetworkSyncMatchBuilder WakeupBudget(TimeSpan value);
    public NetworkSyncMatchBuilder MaxInterpolationDelay(TimeSpan value);
    public NetworkSyncMatchBuilder RewindFailurePolicy(RewindFailurePolicy value);
    public NetworkSyncMatchBuilder OverloadPolicy(NetworkSyncOverloadPolicy value);
    public NetworkSyncMatchBuilder LateActionPolicy(NetworkSyncLateActionPolicy value);
    public NetworkSyncRewindHistory<TRewind> RewindHistory<TRewind>(Func<TRewind> capture);
}
```

**Options**
- `TickRate(value)`: ticks per second. Default 30. It must be greater than 0, at most 1,000,000, and at most the clock frequency. Otherwise it throws `ArgumentOutOfRangeException`.
- `SnapshotRate(value)`: snapshots per second. Default 20. It must be greater than 0. Otherwise it throws `ArgumentOutOfRangeException`.
- `WakeupBudget(value)`: the time budget within which ticks can start in one wake-up. It must be greater than 0. When not set, it is half of one tick length. Otherwise it throws `ArgumentOutOfRangeException`.
- `MaxInterpolationDelay(value)`: the maximum interpolation delay used for rewind validation. It must be greater than 0. When not set, it is three snapshot intervals (`3 / snapshots per second` seconds). Otherwise it throws `ArgumentOutOfRangeException`.
- `RewindFailurePolicy(value)`: the policy when the view-time validation of an action fails. The values are `Reject`, `Current`, and `Clamp`, and the default is `Current`. An undefined value throws `ArgumentOutOfRangeException`. [Lag compensation](07-lag-compensation.en.md) owns the meaning of the values.
- `OverloadPolicy(value)`: the policy when ticks fall behind. The only value is `Resync`, which is the default. An undefined value throws `ArgumentOutOfRangeException`. [Overload and late actions §1](09-overload-and-late-actions.en.md#1-overload) owns it.
- `LateActionPolicy(value)`: the policy for a one-shot action that arrives after its target tick. The values are `Drop` and `NextTick`, and the default is `Drop`. An undefined value throws `ArgumentOutOfRangeException`. [Overload and late actions §2](09-overload-and-late-actions.en.md#2-late-one-shot-actions) owns it.
- Each option can be set only once. Calling it twice throws `InvalidOperationException`. A call whose value validation fails also counts as using that option's one time.
- Right after `ConfigureMatch` finishes, the server checks all the set values once more and passes the same exception out of the Spot configuration when a value is out of range.

**RewindHistory**
- `RewindHistory<TRewind>(capture)` registers `capture`, which returns the state the game keeps for each tick, and returns the history object. The game keeps this object in a field of the Spot and queries it in `Step` (§4.2).
- The server calls `capture` right after it runs one simulation tick. The returned value must be immutable afterward. The history is a fixed-size ring indexed by tick number, and it is cleared when the timeline is re-aligned ([Lag compensation](07-lag-compensation.en.md)).
- A `null` `capture` throws `ArgumentNullException`, and calling it twice throws `InvalidOperationException`.

## 4. Server: tick input and rewind query

### 4.1 Tick input

The `NetworkSyncInputs<TInput, TAction>` that `Step` receives is a read-only view of the per-player input to use for one tick. It is a `ref struct`, so it cannot be kept outside the `Step` call.

```csharp
public readonly ref struct NetworkSyncInputs<TInput, TAction>
{
    public int Count { get; }
    public NetworkSyncPlayerInput<TInput, TAction> this[int index] { get; }
}

public readonly ref struct NetworkSyncPlayerInput<TInput, TAction>
{
    public string ActorId { get; }
    public TInput Input { get; }
    public long? LastAppliedInputTick { get; }
    public bool UsedFallbackInput { get; }
    public int ActionCount { get; }
    public NetworkSyncAction<TAction> GetAction(int index);
}

public readonly record struct NetworkSyncAction<TAction>(
    ulong Id, TAction Payload, NetworkSyncActionValidation? ViewValidation);
```

- `Count` is the number of players whose input was decided for this tick. `this[index]` and `GetAction(index)` throw `IndexOutOfRangeException` for an index out of range.
- `Input` is one of the input received in this tick, the held previous input, and the value `GetMissingInput` made. `UsedFallbackInput` and `LastAppliedInputTick` tell which one. [Input and snapshot §3](05-input-and-snapshot.en.md#3-deciding-the-input-used-for-a-tick) owns the rule.
- The `Id` that `GetAction(index)` returns is the `action_id` the client assigned, and `ViewValidation` has a value only when the action carried a view time (`view`).

### 4.2 Rewind query

```csharp
public enum NetworkSyncActionValidationStatus { Accepted, Rejected, Current, Clamped }

public readonly record struct NetworkSyncActionValidation(
    NetworkSyncActionValidationStatus Status, long FromTick, long ToTick, double Fraction);

public readonly record struct NetworkSyncRewindFrame<TRewind>(
    long FromTick, TRewind From, long ToTick, TRewind To, double Fraction);

public sealed class NetworkSyncRewindHistory<TRewind>
{
    public bool TryGet(NetworkSyncActionValidation? validation, out NetworkSyncRewindFrame<TRewind> frame);
}
```

- `TryGet(validation, out frame)` returns `true` and fills `frame` with the two records and the fraction only when the `Status` of `validation` is `Accepted` or `Clamped` and the records of its `FromTick` and `ToTick` both remain. Otherwise (`null`, `Rejected`, `Current`, or a record that has been pushed out) it returns `false` and `frame` is the default. It does not throw.
- For `Rejected`, the game decides whether to process the action. `Current` means the view time is not used and the action is judged against the current state. [Lag compensation](07-lag-compensation.en.md) owns the decision rule.

## 5. Server: session connection

```csharp
public static class NetworkSyncSession
{
    public static ValueTask<bool> TryRelayAsync(
        ZLinkSessionDispatchContext dispatch, ZLinkMessage payload, IZLinkSessionActor? actor);
}
```

- The game's session handler calls `TryRelayAsync` first for each packet it receives. `actor` is the authenticated Actor of the current binding that the game selects.
- A return of `true` means the packet belongs to network sync, so the game does not process it further. `false` means it is not a network sync packet, so the game processes it.
- It returns `true` when the packet name is `NetworkSyncInputV1` or `NetworkSyncPingV1`. Among them, the following are dropped without being passed to the Actor: when `actor` is `null`, when `dispatch.CanReply` is true (a packet that arrived as a call awaiting a response), and when the byte length of an input packet is 0 or exceeds 4,096. The rest are passed to the match Spot with `actor.RelayAsync(payload)`.
- An exception that `RelayAsync` throws is passed through as is.

## 6. Client

`NetworkSyncClient<TInput, TAction, TState>` of the Unity connector owns the clock and snapshots of one Actor attached to one match. The type arguments are the same `TInput`, `TAction`, and `TState` as on the server. Call it from the same thread that runs the connector.

```csharp
public sealed class NetworkSyncClient<TInput, TAction, TState> : IDisposable
{
    public NetworkSyncClient(TimeSpan? snapshotInterval = null);

    public bool RequiresResynchronization { get; }

    public void Attach(IZlinkStreamConnector connector, string matchId);
    public ValueTask Update();
    public ValueTask<bool> SendInputAsync(
        TInput input, IReadOnlyList<TAction>? actions = null, CancellationToken cancellationToken = default);
    public bool TryGetInterpolation(out SnapshotPair<TState> pair);
    public bool TryGetClientTickInterval(ulong nextClientTick, out TimeSpan interval);
    public NetworkSyncPredictionBuilder<TInput, TAction, TState> Prediction(
        INetworkSyncPredictor<TInput, TState> predictor);
    public bool TryGetPredictionTickInterval(out ulong tick, out TimeSpan interval);
    public void Dispose();
}

public readonly struct SnapshotPair<TState>
{
    public ulong FromTick { get; }
    public ulong ToTick { get; }
    public TState From { get; }
    public TState To { get; }
    public double Ratio { get; }
    public bool IsHolding { get; }
}
```

- The constructor argument `snapshotInterval` is the server's snapshot interval. When omitted, it is 50 milliseconds (20 per second). A value of 0 or less throws `ArgumentOutOfRangeException`. When the server's `SnapshotRate` is changed, this value must be matched.
- `Attach(connector, matchId)`: registers the match's pong and snapshot handlers and observes connection state changes. The connector must use manual dispatch (`ZlinkStreamDispatchMode.Manual`) and the default JSON codec. The errors are `InvalidOperationException` when already attached, `ArgumentNullException` when `connector` is `null`, `ArgumentException` when `matchId` is empty or the connector options do not fit, and `ObjectDisposedException` when already disposed. `matchId` must equal the `SpotId` of the server Spot. Do not call it again on reconnect. The client handles connection state changes by itself ([Reconnect §2](08-reconnect.en.md#2-when-reattaching)).
- `Update()`: call it every frame after the connector's dispatch is processed. It sends a ping that is due, and when nothing is sent it returns an already completed `ValueTask`. Before attaching, it does nothing. [Time synchronization §5](02-time-synchronization.en.md#5-probe-interval) defines the interval.
- `SendInputAsync(input, actions, ct)`: sends an input packet. It returns `true` when the send completes. In the following cases it does not send and returns `false`, and the caller may reuse `actions`.
  - It is not attached or is not ready ([Time synchronization §7](02-time-synchronization.en.md#7-ready-state)).
  - The target tick is at or below the target tick already sent.
- If `ct` is already canceled, it throws `OperationCanceledException`. [Input and snapshot](05-input-and-snapshot.en.md) owns the target tick, the `action_id` assignment, and the rule for attaching a view time.
- `TryGetInterpolation(out pair)`: returns the two snapshots to draw now and the ratio. It returns `false` before ready, and when no new snapshot has arrived and the hold time has ended. When `FromTick` equals `ToTick` (`IsHolding`), the last snapshot is shown as is and `Ratio` is 0. [Timeline anchor](03-timeline-anchor.en.md) owns the rule.
- `TryGetClientTickInterval(nextClientTick, out interval)`: returns the real time to wait until the next simulation tick. It returns `false` until clock synchronization is done. Each call updates `RequiresResynchronization`.
- `RequiresResynchronization`: `true` when the client's tick lead is too far from the target and the match must restart ([Prediction and rollback](06-prediction-and-rollback.en.md)).
- `Dispose()`: releases the handler registrations and the connector reference. It may be called more than once.

### 6.1 Prediction

```csharp
public interface INetworkSyncPredictor<TInput, TState>
{
    byte[] Save();
    void Restore(TState? server);
    void RunTick(ulong tick, TInput input, bool replay);
    bool Matches(TState? server, byte[] predicted);
}

public sealed class NetworkSyncPredictionBuilder<TInput, TAction, TState>
{
    public NetworkSyncPredictionBuilder<TInput, TAction, TState> MaxRecordBytes(int bytes);
    public void Enable();
}
```

- `client.Prediction(predictor)` returns a builder, and prediction turns on only when `Enable()` is called. A `null` `predictor` throws `ArgumentNullException`. If already enabled, `Enable()` throws `InvalidOperationException`.
- `MaxRecordBytes(bytes)`: the maximum bytes the prediction record uses. The default is 1 MiB (1,048,576). A value of 0 or less throws `ArgumentOutOfRangeException`, and calling it twice or after enabling throws `InvalidOperationException`.
- `Save()`: returns the state after running a tick as a byte array. The plugin keeps that array, so the same array must not be reused.
- `Restore(server)`: restores the game state to the state the server confirmed.
- `RunTick(tick, input, replay)`: runs one simulation tick. When `replay` is true, it is running again to correct a mismatch with the server.
- `Matches(server, predicted)`: returns `true` when the server state and the saved prediction are equal within the tolerance the game decides.
- When prediction is on, `SendInputAsync` first runs the target tick with `RunTick`. `TryGetPredictionTickInterval(out tick, out interval)` returns the next tick the prediction will run and the real time until then. It returns `false` when prediction is off or before clock synchronization. [Prediction and rollback](06-prediction-and-rollback.en.md) owns the call order and the replay rule.

## 7. Minimal usage example

The order is server registration, client connection, input, and snapshot reception. The types are chosen for the example.

**Server: Spot and session connection**

```csharp
public readonly record struct Move(double X, double Y);
public readonly record struct Fire(double X, double Y);
public sealed record WorldState(IReadOnlyDictionary<string, Move> Positions);

public sealed class DuelSpot : NetworkSyncSpot<DuelSpot, PlayerActor, Move, Fire, WorldState>
{
    private readonly Dictionary<string, Move> positions = new();

    public DuelSpot(IZLinkSpotContext context, ILogger<DuelSpot> logger) : base(context, logger) { }

    protected override void ConfigureMatch(NetworkSyncMatchBuilder match) =>
        match.TickRate(30).SnapshotRate(20);

    protected override ValueTask<ZLinkSpotActorJoinResult> AdmitPlayerAsync(
        string actorId, ZLinkMessage request, CancellationToken ct) =>
        ValueTask.FromResult(ZLinkSpotActorJoinResult.Accept());

    protected override Move GetMissingInput(string actorId) => default;

    protected override void Step(long epoch, long tick, NetworkSyncInputs<Move, Fire> inputs)
    {
        for (var i = 0; i < inputs.Count; i++)
        {
            var player = inputs[i];
            positions.TryGetValue(player.ActorId, out var current);
            positions[player.ActorId] = new Move(current.X + player.Input.X, current.Y + player.Input.Y);
        }
    }

    protected override WorldState CaptureSnapshot() => new(new Dictionary<string, Move>(positions));
}

// The game's session handler. The game defines PlayerActor, ReadMove, pendingFire, and Draw
public async ValueTask OnDispatchAsync(
    ZLinkSessionDispatchContext dispatch, ZLinkMessage payload, CancellationToken ct)
{
    if (await NetworkSyncSession.TryRelayAsync(dispatch, payload, Context.Actors.Bound.SingleOrDefault()))
        return;
    // The game's handling of its other packets
}
```

**Client: connection, input, and snapshot reception**

```csharp
var connector = ZlinkStreamConnectorFactory.Create(new ZlinkStreamConnectorOptions
{
    Endpoint = endpoint,
    DispatchMode = ZlinkStreamDispatchMode.Manual,
});
await connector.Connect.Async(ct);

var client = new NetworkSyncClient<Move, Fire, WorldState>();
client.Attach(connector, matchId);        // matchId is the SpotId of the server Spot

while (running)
{
    await connector.Dispatch.Async(ct);   // processes the received pongs and snapshots
    await client.Update();                // sends a ping when due

    await client.SendInputAsync(ReadMove(), pendingFire is { } fire ? new[] { fire } : null, ct);

    if (client.TryGetInterpolation(out var pair))
        Draw(pair.From, pair.To, pair.Ratio);
}
```

- On the server, `Step` receives the input every tick and changes the state, and at each snapshot time `CaptureSnapshot` sends the same full state to all receivers.
- Before the client is ready, `SendInputAsync` returns `false` and `TryGetInterpolation` returns `false`. It is ready once a time synchronization sample and two snapshots have been collected.

## 8. Not in the public interface

The techniques that [Techniques and coverage](10-techniques-and-coverage.en.md) lists as "Required" or "Deferred" (delta snapshot, area of interest, desync checksum, network condition simulator, state definition code generation, server physics integration, and UDP transport) have no implementation, so they have no public interface. Common types and quantization have no verdict, and quantization is used only for the view-time fraction of the wire (`fraction_q16`).

## 9. Undecided

- The range of serialization formats usable for the public type arguments (`TInput`, `TAction`, `TState`) of the server and the client (codecs other than JSON) is not decided. For now the client accepts only the default JSON codec.

## 10. Verification requirements

This section is verified with only the public builder and callbacks of the server plugin and the public surface of the client.

**Server builder**
- Calling the same builder option twice throws `InvalidOperationException`.
- `TickRate(0)` throws `ArgumentOutOfRangeException`.
- Passing a `null` capture to `RewindHistory` throws `ArgumentNullException`.

**Server callbacks**
- The value of a player who sent input appears in the `Step` input, and a tick without input is distinguished by `UsedFallbackInput`.
- `RewindHistory.TryGet` returns `false` for a `Rejected` or `Current` validation result.

**Session connection**
- An input packet of length 0 is not passed to the Actor, and `TryRelayAsync` returns `true`.
- It returns `false` for a packet that does not belong to network sync.

**Client**
- Before ready, `SendInputAsync` returns `false` and `TryGetInterpolation` returns `false`.
- Attaching a connector that is not manual dispatch throws `ArgumentException`.
- Calling `Attach` twice throws `InvalidOperationException`.
- Calling `Enable()` of the prediction builder twice throws `InvalidOperationException`.
