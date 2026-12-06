<!-- SPDX-License-Identifier: LicenseRef-Zlink -->
# Network sync server plugin

`Zlink.NetworkSync.Server` is the server plugin that runs one match in one ZLink Framework User Spot. `Simulation/` is the match tick and input buffer core, which does not reference the Framework. `Server/` connects that core to the public Framework API (Spot timer, SpotWide execution, typed Actor packet handlers, `BoundSession.Send`). The wire format is owned by [`../protocol/`](../protocol/README.md).

## Usage

- A match Spot derives from `NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState>` and implements `AdmitPlayerAsync`, `GetMissingInput`, `Step` and `CaptureSnapshot`. Register it with SpotWide execution and relocation disabled.
- **Session dispatch must go through `NetworkSyncSession.TryRelayAsync`.** The input byte limit is checked only at the Session ingress against the original payload length, because the typed Spot handler does not receive the original bytes. Input forwarded to the Actor without this call skips the size check.
- Each recipient holds at most one send admission in progress and the newest full snapshot not yet sent. Ticks never wait for an admission, so a slow client does not block the Spot.
- If the simulation (`Step` or `CaptureSnapshot`) throws, the timer stops and the Spot closes.
- `match.OverloadPolicy(NetworkSyncOverloadPolicy.Resync)` is the default; keep it unless the game defines another supported overload mode.
- `match.LateActionPolicy(NetworkSyncLateActionPolicy.Drop)` is the default; choose `NextTick` when late one-time actions should still run, such as in cooperative or puzzle games.

### Rewinding action views

Register the immutable game state needed for hit checks once in `ConfigureMatch`. The plugin captures it after every simulation tick. In `Step`, query each action's validation and judge against the interpolated view when both records are available; otherwise use the current state:

```csharp
protected override void ConfigureMatch(NetworkSyncMatchBuilder match)
{
    _history = match.RewindHistory(() => CapturePositions());
}

protected override void Step(long epoch, long tick, NetworkSyncInputs<Input, Action> inputs)
{
    for (var index = 0; index < inputs.Count; index++)
    {
        var actions = inputs[index];
        for (var actionIndex = 0; actionIndex < actions.ActionCount; actionIndex++)
        {
            var action = actions.GetAction(actionIndex);
            if (_history.TryGet(action.ViewValidation, out var f))
                Hit(Lerp(f.From, f.To, f.Fraction));
            else
                Hit(current);
        }
    }
}
```

The game chooses which state to capture and how to interpolate it. The plugin owns the bounded tick history and returns the validated adjacent records.

## Metrics

The server plugin owns the `zlink.network_sync` meter (versioned with the plugin assembly). Its `zlink.network_sync.actions.late_dropped` counter, unit `{action}`, counts one-time actions dropped under `LateActionPolicy.Drop` when their input arrives after the target tick. It has no tags. Subscribe with `MeterListener` or OpenTelemetry `AddMeter("zlink.network_sync")`.

## Verification

`dotnet test Simulation.Tests` and `dotnet test Server.Tests` (Server.Tests needs Redis at `ZLINK_REDIS_TEST_ENDPOINT`, default `127.0.0.1:6379`). CI is `.github/workflows/network-sync-server.yml`.

From `plugins/network-sync/server`, build and test against packages made from this checkout. Set `NUGET_PACKAGES` to a fresh directory if the same package versions are already cached:

```bash
source_dir=$(bash ../../../scripts/local-package/dotnet/build-framework-wsl.sh)
export RestoreAdditionalProjectSources="$source_dir"
dotnet build Server && dotnet test Server.Tests
```
