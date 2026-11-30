<!-- SPDX-License-Identifier: LicenseRef-Zlink -->
# Network sync server plugin

`Zlink.NetworkSync.Server`는 ZLink Framework의 User Spot 하나에서 매치 하나를 돌리는 서버 plugin입니다. `Simulation/`은 Framework를 참조하지 않는 매치 틱·입력 버퍼 코어이고, `Server/`는 그 코어를 공개 Framework API(Spot timer, SpotWide 실행, typed Actor packet handler, `BoundSession.Send`)에 연결합니다. wire 형식은 [`../protocol/`](../protocol/README.ko.md)이 정합니다.

## 사용

- 매치 Spot은 `NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState>`를 상속하고 `AdmitPlayerAsync`, `GetMissingInput`, `Step`, `CaptureSnapshot`을 구현합니다. 등록할 때 SpotWide 실행과 relocation 끔을 지정합니다.
- **Session dispatch에서 `NetworkSyncSession.TryRelayAsync`를 반드시 거칩니다.** 입력 byte 상한은 Session ingress에서 원래 payload 길이로만 검사합니다(typed Spot handler는 원래 바이트를 받지 못합니다). 이 호출을 거치지 않고 입력을 Actor로 넘기면 크기 검사가 빠집니다.
- 수신자마다 진행 중인 send admission 하나와 아직 보내지 않은 최신 full snapshot 하나만 둡니다. 틱은 admission을 기다리지 않으므로 느린 client가 Spot을 막지 않습니다.
- 시뮬레이션(`Step`·`CaptureSnapshot`)이 예외를 던지면 timer를 멈추고 Spot을 닫습니다.
- `match.OverloadPolicy(NetworkSyncOverloadPolicy.Resync)`가 기본값입니다. 다른 과부하 방식이 지원될 때만 바꾸십시오.
- `match.LateActionPolicy(NetworkSyncLateActionPolicy.Drop)`가 기본값입니다. 협동·퍼즐 게임처럼 늦은 일회성 행동도 실행해야 하면 `NextTick`을 고르십시오.

### 행동 뷰 되감기

히트 판정에 필요한 불변 게임 상태를 `ConfigureMatch`에서 한 번 등록합니다. plugin은 시뮬레이션 틱마다 상태를 캡처합니다. `Step`에서는 각 행동의 시점 검증 결과를 조회해, 두 레코드가 모두 있으면 보간한 뷰로 판정하고 그렇지 않으면 현재 상태로 판정합니다:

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

게임은 캡처할 상태와 보간 방법을 선택합니다. plugin은 틱 이력을 제한된 크기로 유지하고 검증된 인접 레코드를 반환합니다.

## Metrics

서버 plugin은 plugin 어셈블리 버전을 사용하는 `zlink.network_sync` Meter를 소유합니다. `zlink.network_sync.actions.late_dropped` counter는 단위 `{action}`이며, target tick보다 늦게 도착해 `LateActionPolicy.Drop`으로 버린 일회성 행동 수를 셉니다. tag는 없습니다. `MeterListener` 또는 OpenTelemetry `AddMeter("zlink.network_sync")`로 구독할 수 있습니다.

## 검증

`dotnet test Simulation.Tests`와 `dotnet test Server.Tests`(Server.Tests는 `ZLINK_REDIS_TEST_ENDPOINT`의 Redis가 필요합니다. 기본 `127.0.0.1:6379`). CI는 `.github/workflows/network-sync-server.yml`입니다.

`plugins/network-sync/server`에서 현재 checkout으로 만든 package를 사용해 빌드하고 시험합니다. 같은 버전의 package가 이미 캐시에 있으면 `NUGET_PACKAGES`를 새로운 디렉터리로 지정합니다:

```bash
source_dir=$(bash ../../../scripts/local-package/dotnet/build-framework-wsl.sh)
export RestoreAdditionalProjectSources="$source_dir"
dotnet build Server && dotnet test Server.Tests
```
