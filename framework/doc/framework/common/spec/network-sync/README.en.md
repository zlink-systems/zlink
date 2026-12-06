# Network sync

[Spec table of contents](../server/README.en.md)

Network sync is the contract of a plugin that aligns the screens of multiple clients to the same match time in a server-authoritative real-time match. A server plugin and a client connector plugin form a pair. [wire v1](../../../../../../plugins/network-sync/protocol/README.md) owns the wire definition between the two plugins.

| Document | Scope |
|---|---|
| [01. Scope and architecture](01-scope-and-architecture.en.md) | What is defined and what is not, architecture |
| [02. Time synchronization](02-time-synchronization.en.md) | RTT measurement, sample rules, delay and jitter estimation |
| [03. Timeline anchor](03-timeline-anchor.en.md) | Anchor fields, epoch, server tick estimation |
| [04. Tick loop](04-tick-loop.en.md) | Tick numbers, wake-up, execution budget, Spot registration |

## Transport used

Network sync currently runs on the STREAM of [Stream Connector](../stream-connector/README.en.md).
