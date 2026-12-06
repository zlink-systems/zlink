# 네트워크 동기화

[스펙 목차](../server/README.ko.md)

네트워크 동기화는 서버가 권위를 갖는 실시간 매치에서 여러 client의 화면을 같은 매치 시간에 맞추는 플러그인의 계약이다. 서버 플러그인과 client connector 플러그인이 짝을 이룬다. 두 플러그인 사이의 wire 정의는 [wire v1](../../../../../../plugins/network-sync/protocol/README.md)이 소유한다.

| 문서 | 범위 |
|---|---|
| [01. 범위와 구성](01-scope-and-architecture.ko.md) | 정하는 것과 정하지 않는 것, 구성 |
| [02. 시간 동기화](02-time-synchronization.ko.md) | RTT 측정, 표본 규칙, 지연과 지터 추정 |
| [03. 타임라인 앵커](03-timeline-anchor.ko.md) | 기준점 필드, epoch, 서버 틱 추정 |
| [04. 틱 루프](04-tick-loop.ko.md) | 틱 번호, 깨어남, 실행 예산, Spot 등록 |

## 사용하는 전송

현재 네트워크 동기화는 [Stream Connector](../stream-connector/README.ko.md)의 STREAM 위에서 동작한다.
