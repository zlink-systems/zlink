---
title: "공개 인터페이스"
---

[네트워크 동기화 목차](README.ko.md) · [이전: 10. 기법과 적용 범위](10-techniques-and-coverage.ko.md)

# 공개 인터페이스

> 이 문서는 게임이 서버 플러그인과 Unity connector에서 직접 쓰는 공개 선언의 시그니처, 호출 시점, 반환, 오류를 정한다. 각 동작의 규칙은 해당 문서가 소유하고, 이 문서는 그 규칙에 접근하는 이름과 모양만 정한다. [기법과 적용 범위](10-techniques-and-coverage.ko.md)의 '필수' 기법은 아직 구현하지 않았으므로 공개 인터페이스가 없다.

## 1. 범위와 이름 공간

- 서버 플러그인의 공개 선언은 이름 공간 `Zlink.NetworkSync.Server`와 `Zlink.NetworkSync.Simulation`에 있다. 입력 검증 결과 타입(`NetworkSyncActionValidation`, `NetworkSyncActionValidationStatus`)과 정책 열거형(`NetworkSyncOverloadPolicy`, `NetworkSyncLateActionPolicy`)은 `Zlink.NetworkSync.Simulation`에 있고, 나머지는 `Zlink.NetworkSync.Server`에 있다.
- Unity connector(client)의 공개 선언은 이름 공간 `Zlink.NetworkSync`에 있다.
- 이 문서에 없는 타입과 멤버(wire v1 packet 클래스, 틱 코어, 시계, 표본 보관 구조)는 공개 인터페이스가 아니다. 게임은 이를 직접 쓰지 않는다. wire v1은 [wire v1](../../../../../../plugins/network-sync/protocol/README.md)이 소유한다.
- 코드 예시는 C#이다.

## 2. 서버: 매치 Spot

게임은 `NetworkSyncSpot<TSpot, TActor, TInput, TAction, TState>`를 상속해 매치 Spot을 만든다.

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

- 타입 인자: `TSpot`은 게임이 상속해 만든 Spot 자신이고, `TActor`는 게임의 Actor 타입이며, `TInput`은 매 틱 보내는 입력, `TAction`은 일회성 행동, `TState`는 스냅샷에 실리는 전체 상태이다. 세 타입은 wire v1 JSON으로 직렬화된다.
- 등록: 매치 Spot은 SpotWide 실행 방식으로 등록하고 재배치를 꺼야 한다. 플러그인은 이를 검사하지 않는다([틱 루프 §5](04-tick-loop.ko.md#5-spot-등록)).
- 생성자는 Framework가 넘기는 `IZLinkSpotContext`와 로거를 받는다. `Context`로 Spot의 식별자(`SpotId`)와 timer, handler 등록, 닫기를 쓴다. `SpotId`가 wire v1의 `match_id`이다.

### 2.1 callback 호출 시점과 계약

모든 callback은 Spot의 handler 큐에서 한 번에 하나씩 실행된다. callback 안에서 게임 상태를 바꿔도 된다.

- `ConfigureMatch(match)`: Spot 구성 단계(`IZLinkSpot.Configure`)에서 입력·ping handler를 등록한 직후 한 번 불린다. 기본 구현은 아무것도 하지 않는다. builder 옵션과 `RewindHistory` 등록은 여기서만 한다(§3). 예외는 그대로 전달된다.
- `OnMatchInitializeAsync(ct)`: Spot 초기화 때 매치 시간축을 만들고 `network-sync-tick` timer를 등록하기 전에 한 번 불린다. 기본 구현은 즉시 끝난다.
- `AdmitPlayerAsync(actorId, request, ct)`: 플레이어의 입장 요청마다 불린다. `ZLinkSpotActorJoinResult.Accept()` 또는 `Reject()`를 돌려준다. 이 callback은 반드시 구현해야 한다.
- `OnPlayerJoinedAsync(actor, ct)`: 입장이 받아들여져 플레이어가 매치에 들어간 뒤 불린다.
- `OnPlayerLeftAsync(actor, ct)`: 플레이어가 매치에서 나간 뒤 불린다. 서버는 그 플레이어의 입력 기록과 스냅샷 수신 상태를 지운다([재접속 §3](08-reconnect.ko.md#3-매치에서-나갔다-다시-들어올-때)).
- `OnPlayerDisconnectedAsync(actor, ct)`: Framework가 플레이어의 연결이 닫혔다고 알릴 때 불린다. 같은 Actor에 새 연결이 먼저 연결되면 옛 연결의 끊김은 불리지 않는다. 플레이어를 일시정지하거나 제거하는 시간 정책은 게임이 이 안에서 정한다. 플러그인은 timer를 두지 않는다([재접속 §1](08-reconnect.ko.md#1-끊기는-동안)).
- `OnMatchClosingAsync(context, ct)`: Spot이 닫힐 때 불린다. 서버는 이 callback 전에 모든 수신자를 정리한다.
- `GetMissingInput(actorId)`: 어떤 플레이어의 입력이 없고 유지할 직전 입력도 없을 때 그 틱의 입력으로 쓸 값을 돌려준다. 규칙은 [입력과 스냅샷 §3](05-input-and-snapshot.ko.md#3-틱에-쓰는-입력-정하기)이 소유한다.
- `Step(epoch, tick, inputs)`: 시뮬레이션 틱 하나를 실행한다. 동기 호출이며 안에서 기다리지 않는다([틱 루프 §4](04-tick-loop.ko.md#4-시뮬레이션-호출)). `epoch`와 `tick`은 서버가 센 시간축 번호이다. `inputs`는 이 호출 안에서만 유효하다(§4).
- `CaptureSnapshot()`: 스냅샷을 보낼 때가 됐고 수신자가 하나 이상일 때 한 번 불리며, 모든 수신자에게 같은 값이 간다. 값은 캡처한 뒤 바뀌지 않는 불변 값이어야 한다. 전체 상태를 돌려준다. 델타와 수신자별 필터는 공개 인터페이스에 없다([기법과 적용 범위 §5](10-techniques-and-coverage.ko.md#5-구현하지-않은-기법과-시작-조건)).
- 오류: `Step`이나 `CaptureSnapshot` 같은 틱 처리 중 처리되지 않은 예외가 나면 서버는 Spot 닫기를 요청하고 예외를 다시 던진다. 닫기가 끝나기를 기다리지 않는다([틱 루프 §1](04-tick-loop.ko.md#1-틱-번호의-소유)).

## 3. 서버: 매치 builder

`ConfigureMatch`가 받는 `NetworkSyncMatchBuilder`는 매치 옵션을 정한다. 모든 메서드는 builder 자신을 돌려주므로 이어 쓸 수 있다. 호출하지 않은 옵션은 기본값을 쓴다. 게임이 직접 만들 수 없다.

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

**옵션**
- `TickRate(value)`: 초당 틱 수. 기본 30. 0보다 크고 1,000,000 이하이며 시계 주파수 이하여야 한다. 벗어나면 `ArgumentOutOfRangeException`이다.
- `SnapshotRate(value)`: 초당 스냅샷 수. 기본 20. 0보다 커야 한다. 아니면 `ArgumentOutOfRangeException`이다.
- `WakeupBudget(value)`: 한 번 깨어날 때 틱을 시작할 수 있는 시간 예산. 0보다 커야 한다. 설정하지 않으면 틱 하나 길이의 절반이다. 아니면 `ArgumentOutOfRangeException`이다.
- `MaxInterpolationDelay(value)`: 지연 보상 검증에 쓰는 최대 보간 지연. 0보다 커야 한다. 설정하지 않으면 스냅샷 간격의 세 배(`3 / 초당 스냅샷 수`초)이다. 아니면 `ArgumentOutOfRangeException`이다.
- `RewindFailurePolicy(value)`: 행동의 보기 시각 검증이 실패했을 때의 정책. 값은 `Reject`, `Current`, `Clamp`이고 기본은 `Current`이다. 정의되지 않은 값이면 `ArgumentOutOfRangeException`이다. 값의 뜻은 [지연 보상](07-lag-compensation.ko.md)이 소유한다.
- `OverloadPolicy(value)`: 틱이 밀렸을 때의 정책. 값은 `Resync` 하나이고 기본값이다. 정의되지 않은 값이면 `ArgumentOutOfRangeException`이다. [과부하와 늦은 행동 §1](09-overload-and-late-actions.ko.md#1-과부하)이 소유한다.
- `LateActionPolicy(value)`: 목표 틱이 지난 뒤 도착한 일회성 행동의 정책. 값은 `Drop`, `NextTick`이고 기본은 `Drop`이다. 정의되지 않은 값이면 `ArgumentOutOfRangeException`이다. [과부하와 늦은 행동 §2](09-overload-and-late-actions.ko.md#2-늦은-일회성-행동)가 소유한다.
- 모든 옵션은 하나당 한 번만 설정할 수 있다. 두 번 부르면 `InvalidOperationException`이다. 값 검증에 실패한 호출도 그 옵션의 한 번을 쓴 것으로 센다.
- 서버는 `ConfigureMatch`가 끝난 직후 설정한 값 전체를 한 번 더 검사하고, 어긋나면 같은 예외를 `Spot` 구성 밖으로 전달한다.

**RewindHistory**
- `RewindHistory<TRewind>(capture)`는 틱마다 게임이 남길 상태를 돌려주는 `capture`를 등록하고 기록 객체를 돌려준다. 게임은 이 객체를 Spot의 필드에 보관해 `Step`에서 조회한다(§4.2).
- `capture`는 시뮬레이션 틱 하나를 실행한 직후 서버가 부른다. 돌려주는 값은 이후 바뀌지 않는 불변 값이어야 한다. 기록은 틱 번호로 색인한 고정 크기 링이고, 시간축을 다시 맞추면 비워진다([지연 보상](07-lag-compensation.ko.md)).
- `capture`가 `null`이면 `ArgumentNullException`, 두 번 부르면 `InvalidOperationException`이다.

## 4. 서버: 틱 입력과 지연 보상 조회

### 4.1 틱 입력

`Step`이 받는 `NetworkSyncInputs<TInput, TAction>`는 한 틱에 쓸 플레이어별 입력의 읽기 전용 뷰이다. `ref struct`이므로 `Step` 호출 밖에 보관할 수 없다.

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

- `Count`는 이 틱에 입력을 정한 플레이어 수이다. `this[index]`와 `GetAction(index)`는 범위 밖 index에 `IndexOutOfRangeException`을 던진다.
- `Input`은 이 틱에 받은 입력, 직전 입력을 유지한 값, `GetMissingInput`이 만든 값 중 하나이다. 어느 쪽인지는 `UsedFallbackInput`과 `LastAppliedInputTick`이 알려 준다. 규칙은 [입력과 스냅샷 §3](05-input-and-snapshot.ko.md#3-틱에-쓰는-입력-정하기)이 소유한다.
- `GetAction(index)`가 돌려주는 `Id`는 client가 붙인 `action_id`이고, `ViewValidation`은 행동이 보기 시각(`view`)을 실었을 때만 값이 있다.

### 4.2 지연 보상 조회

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

- `TryGet(validation, out frame)`는 `validation`의 `Status`가 `Accepted` 또는 `Clamped`이고, 그 `FromTick`과 `ToTick`의 기록이 모두 남아 있을 때만 `true`를 돌려주고 `frame`에 두 기록과 비율을 채운다. 그 밖이면(`null`, `Rejected`, `Current`, 기록이 밀려남) `false`이고 `frame`은 기본값이다. 예외를 던지지 않는다.
- `Rejected`이면 행동을 처리할지는 게임이 정한다. `Current`이면 보기 시각을 쓰지 않고 현재 상태로 판정한다는 뜻이다. 결정 규칙은 [지연 보상](07-lag-compensation.ko.md)이 소유한다.

## 5. 서버: session 연결

```csharp
public static class NetworkSyncSession
{
    public static ValueTask<bool> TryRelayAsync(
        ZLinkSessionDispatchContext dispatch, ZLinkMessage payload, IZLinkSessionActor? actor);
}
```

- 게임의 session handler는 패킷을 받을 때마다 `TryRelayAsync`를 먼저 부른다. `actor`는 게임이 고른, 인증된 현재 바인딩의 Actor이다.
- 반환이 `true`이면 network sync의 패킷이므로 게임은 그 패킷을 더 처리하지 않는다. `false`이면 network sync의 패킷이 아니므로 게임이 처리한다.
- 패킷 이름이 `NetworkSyncInputV1` 또는 `NetworkSyncPingV1`이면 `true`를 돌려준다. 그중 아래는 Actor로 넘기지 않고 버린다. `actor`가 `null`일 때, `dispatch.CanReply`가 참일 때(응답을 기다리는 호출로 온 패킷), 입력 패킷의 바이트 길이가 0이거나 4,096을 넘을 때이다. 나머지는 `actor.RelayAsync(payload)`로 매치 Spot에 넘긴다.
- 예외는 `RelayAsync`가 던진 것을 그대로 전달한다.

## 6. 클라이언트

Unity connector의 `NetworkSyncClient<TInput, TAction, TState>`는 매치 하나에 붙은 Actor 하나의 시계와 스냅샷을 소유한다. 타입 인자는 서버와 같은 `TInput`, `TAction`, `TState`이다. connector를 돌리는 스레드와 같은 스레드에서 부른다.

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

- 생성자 `snapshotInterval`은 서버의 스냅샷 간격이다. 생략하면 50밀리초(초당 20)이다. 0 이하이면 `ArgumentOutOfRangeException`이다. 서버의 `SnapshotRate`를 바꾸면 이 값도 맞춰야 한다.
- `Attach(connector, matchId)`: 매치의 pong과 스냅샷 handler를 등록하고 연결 상태 변화를 관찰한다. connector는 수동 dispatch(`ZlinkStreamDispatchMode.Manual`)와 기본 JSON codec이어야 한다. 오류는 이미 붙었으면 `InvalidOperationException`, `connector`가 `null`이면 `ArgumentNullException`, `matchId`가 비었거나 connector 옵션이 맞지 않으면 `ArgumentException`, 이미 `Dispose`했으면 `ObjectDisposedException`이다. `matchId`는 서버 Spot의 `SpotId`와 같아야 한다. 재접속 때 다시 부르지 않는다. 연결 상태 변화는 client가 알아서 처리한다([재접속 §2](08-reconnect.ko.md#2-다시-붙을-때)).
- `Update()`: 매 프레임 connector의 dispatch를 처리한 뒤 부른다. 보낼 때가 된 ping을 보내고, 보낸 것이 없으면 이미 끝난 `ValueTask`를 돌려준다. 붙기 전에 부르면 아무것도 하지 않는다. 간격은 [시간 동기화 §5](02-time-synchronization.ko.md#5-probe-간격)가 정한다.
- `SendInputAsync(input, actions, ct)`: 입력 패킷을 보낸다. 전송이 끝나면 `true`이다. 아래 경우에는 보내지 않고 `false`를 돌려주며, 호출한 쪽은 `actions`를 다시 쓸 수 있다.
  - 붙지 않았거나 준비 전일 때([시간 동기화 §7](02-time-synchronization.ko.md#7-준비-상태))
  - 목표 틱이 이미 보낸 목표 틱 이하일 때
- `ct`가 이미 취소됐으면 `OperationCanceledException`이다. 목표 틱과 `action_id` 부여, 보기 시각 첨부 규칙은 [입력과 스냅샷](05-input-and-snapshot.ko.md)이 소유한다.
- `TryGetInterpolation(out pair)`: 지금 그릴 두 스냅샷과 비율을 돌려준다. 준비 전이거나 새 스냅샷이 없어 유지 시간이 끝났으면 `false`이다. `FromTick`과 `ToTick`이 같으면(`IsHolding`) 마지막 스냅샷을 그대로 보여 준다는 뜻이고 `Ratio`는 0이다. 규칙은 [타임라인 앵커](03-timeline-anchor.ko.md)가 소유한다.
- `TryGetClientTickInterval(nextClientTick, out interval)`: 다음 시뮬레이션 틱까지 기다릴 실제 시간을 돌려준다. 시계 동기화가 끝나기 전에는 `false`이다. 호출할 때마다 `RequiresResynchronization`을 갱신한다.
- `RequiresResynchronization`: client의 틱 앞서감이 목표와 너무 떨어져 매치를 다시 시작해야 하면 `true`이다([예측과 롤백](06-prediction-and-rollback.ko.md)).
- `Dispose()`: handler 등록을 풀고 connector 참조를 놓는다. 여러 번 불러도 된다.

### 6.1 예측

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

- `client.Prediction(predictor)`는 builder를 돌려주고, `Enable()`을 불러야 예측이 켜진다. `predictor`가 `null`이면 `ArgumentNullException`이다. 이미 켰으면 `Enable()`이 `InvalidOperationException`이다.
- `MaxRecordBytes(bytes)`: 예측 기록이 쓸 최대 바이트. 기본은 1 MiB(1,048,576)이다. 0 이하이면 `ArgumentOutOfRangeException`이고, 두 번 부르거나 켠 뒤에 부르면 `InvalidOperationException`이다.
- `Save()`: 틱을 실행한 뒤의 상태를 바이트 배열로 돌려준다. 플러그인이 그 배열을 보관하므로 같은 배열을 다시 쓰면 안 된다.
- `Restore(server)`: 서버가 확정한 상태로 게임 상태를 되돌린다.
- `RunTick(tick, input, replay)`: 시뮬레이션 한 틱을 실행한다. `replay`가 참이면 서버와 어긋난 것을 바로잡으려고 다시 실행하는 것이다.
- `Matches(server, predicted)`: 서버 상태와 저장한 예측이 게임이 정한 허용 오차 안에서 같으면 `true`를 돌려준다.
- 예측을 켜면 `SendInputAsync`가 목표 틱을 `RunTick`으로 먼저 실행한다. `TryGetPredictionTickInterval(out tick, out interval)`은 예측이 실행할 다음 틱과 그때까지의 실제 시간을 돌려준다. 예측이 꺼져 있거나 시계 동기화 전이면 `false`이다. 호출 순서와 재생 규칙은 [예측과 롤백](06-prediction-and-rollback.ko.md)이 소유한다.

## 7. 최소 사용 예시

서버 등록 → client 연결 → 입력 → 스냅샷 수신 순서이다. 타입은 예시로 정한 것이다.

**서버: Spot과 session 연결**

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

// 게임의 session handler. PlayerActor, ReadMove, pendingFire, Draw는 게임이 정의한다
public async ValueTask OnDispatchAsync(
    ZLinkSessionDispatchContext dispatch, ZLinkMessage payload, CancellationToken ct)
{
    if (await NetworkSyncSession.TryRelayAsync(dispatch, payload, Context.Actors.Bound.SingleOrDefault()))
        return;
    // 게임의 다른 패킷 처리
}
```

**client: 연결, 입력, 스냅샷 수신**

```csharp
var connector = ZlinkStreamConnectorFactory.Create(new ZlinkStreamConnectorOptions
{
    Endpoint = endpoint,
    DispatchMode = ZlinkStreamDispatchMode.Manual,
});
await connector.Connect.Async(ct);

var client = new NetworkSyncClient<Move, Fire, WorldState>();
client.Attach(connector, matchId);        // matchId는 서버 Spot의 SpotId

while (running)
{
    await connector.Dispatch.Async(ct);   // 받은 pong과 스냅샷을 처리한다
    await client.Update();                // 필요하면 ping을 보낸다

    await client.SendInputAsync(ReadMove(), pendingFire is { } fire ? new[] { fire } : null, ct);

    if (client.TryGetInterpolation(out var pair))
        Draw(pair.From, pair.To, pair.Ratio);
}
```

- 서버 쪽 `Step`은 매 틱 입력을 받아 상태를 바꾸고, 스냅샷 시점마다 `CaptureSnapshot`이 모든 수신자에게 같은 전체 상태를 보낸다.
- client는 준비 전에는 `SendInputAsync`가 `false`를 돌려주고 `TryGetInterpolation`이 `false`를 돌려준다. 시간 동기화 표본과 스냅샷 둘이 모이면 준비가 끝난다.

## 8. 공개 인터페이스에 없는 것

[기법과 적용 범위](10-techniques-and-coverage.ko.md)가 '필수'나 '보류'로 적은 기법(델타 스냅샷, 관심 영역, desync 체크섬, 네트워크 조건 시뮬레이터, 상태 정의 코드 생성, 서버 물리 연동, UDP 전송)은 구현이 없으므로 공개 인터페이스도 없다. 공통 타입과 양자화는 판정이 없고, 양자화는 wire의 보기 시각 비율(`fraction_q16`)에만 쓰인다.

## 9. 미정

- 서버와 client의 공개 타입 인자(`TInput`, `TAction`, `TState`)에 쓸 수 있는 직렬화 형식의 범위(JSON 외 codec)는 정하지 않았다. 지금 client는 기본 JSON codec만 받는다.

## 10. 검증 요구

이 절은 서버 플러그인의 공개 builder와 callback, client의 공개 표면만으로 확인한다.

**서버 builder**
- 같은 builder 옵션을 두 번 부르면 `InvalidOperationException`이다.
- `TickRate(0)`은 `ArgumentOutOfRangeException`이다.
- `RewindHistory`에 `null` capture를 넘기면 `ArgumentNullException`이다.

**서버 callback**
- 입력을 보낸 플레이어의 `Step` 입력에 그 값이 실리고, 입력이 없는 틱에는 `UsedFallbackInput`으로 구분된다.
- `RewindHistory.TryGet`은 `Rejected`나 `Current` 검증 결과에 `false`를 돌려준다.

**session 연결**
- 길이가 0인 입력 패킷은 Actor로 넘어가지 않고 `TryRelayAsync`는 `true`를 돌려준다.
- network sync의 것이 아닌 패킷에는 `false`를 돌려준다.

**client**
- 준비 전에 `SendInputAsync`는 `false`, `TryGetInterpolation`은 `false`를 돌려준다.
- 수동 dispatch가 아닌 connector를 `Attach`하면 `ArgumentException`이다.
- `Attach`를 두 번 부르면 `InvalidOperationException`이다.
- 예측 builder의 `Enable()`을 두 번 부르면 `InvalidOperationException`이다.
