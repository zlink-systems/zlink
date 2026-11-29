# SPDX-License-Identifier: MPL-2.0

from pathlib import Path
from types import SimpleNamespace

import pytest

import zlink


@pytest.fixture
def perf_common(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[1] / "perf" / "single"))
    import perf_common

    return perf_common


class Part:
    def __init__(self, data):
        self.data = data
        self.reads = 0

    def __len__(self):
        return len(self.data)

    def to_bytes(self):
        self.reads += 1
        return bytes(self.data)

    def read_into(self, buffer, offset=0):
        self.reads += 1
        count = min(len(buffer), len(self.data) - offset)
        buffer[:count] = self.data[offset:offset + count]
        return count


@pytest.mark.parametrize("part_count", [1, 2])
def test_one_way_receiver_only_reads_valid_sized_headers_and_stop(
    perf_common, monkeypatch, part_count
):
    monkeypatch.setattr(perf_common, "_MEASUREMENT_PART_COUNT", part_count)
    payload = perf_common.new_payload(64)
    perf_common.stamp_payload(payload, phase=1, run_id=42, seq=1, sent_ts_ns=100)
    header, short, stop, tail = Part(payload), Part(b"s"), Part(perf_common.STOP_TOKEN), Part(b"")
    suffix = (tail,) if part_count == 2 else ()
    frames = iter([(short, *suffix), (header, *suffix), (stop,)])
    poller = SimpleNamespace(close=lambda: None)
    monkeypatch.setattr(perf_common, "new_socket_poller", lambda *_: (poller, []))
    monkeypatch.setattr(perf_common, "safe_poll", lambda *_: 1)
    monkeypatch.setattr(perf_common, "_recv_storage", lambda _: SimpleNamespace(parts=()))
    clock = SimpleNamespace(monotonic_ns=lambda: 101)
    monkeypatch.setattr(perf_common, "time", clock)
    latencies = []

    def recv_into(storage, *, flags):
        assert flags == int(zlink.RecvFlags.DONT_WAIT)
        storage.parts = next(frames)
        return True

    assert perf_common.run_one_way_receiver_public_recv(
        SimpleNamespace(recv_into=recv_into),
        msg_size=64,
        run_id=42,
        active_end=1.0,
        received=0,
        latency_sampler=SimpleNamespace(add=latencies.append),
    ) == 1
    assert (short.reads, header.reads, tail.reads, stop.reads) == (0, 1, 0, 1)
    assert latencies == [1]

