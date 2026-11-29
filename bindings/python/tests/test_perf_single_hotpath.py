# SPDX-License-Identifier: MPL-2.0

from pathlib import Path
import struct
from types import SimpleNamespace
import pytest


@pytest.fixture
def hotpath(monkeypatch):
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[1] / "perf" / "single"))
    monkeypatch.syspath_prepend(str(Path(__file__).resolve().parents[1] / "perf"))
    import perf_common
    import perf_metrics

    return perf_common, perf_metrics


@pytest.mark.parametrize("size", [29, 64, 1024])
@pytest.mark.parametrize("seq,run_id,sent_ts_ns", [(1, 7, 123456), (99, 0xFFFFFFFF, 987654321)])
def test_single_stamp_matches_public_stamp(hotpath, monkeypatch, size, seq, run_id, sent_ts_ns):
    _, metrics = hotpath
    monkeypatch.setattr(metrics.time, "monotonic_ns", lambda: sent_ts_ns)
    expected = bytearray(size)
    actual = bytearray(size)
    metrics.stamp_payload(
        expected, phase=1, run_id=run_id, seq=seq, sent_ts_ns=sent_ts_ns
    )
    metrics.stamp_single_payload(actual, run_id, seq)
    assert actual == expected


def test_single_stamp_uses_fresh_monotonic_timestamp(hotpath, monkeypatch):
    _, metrics = hotpath
    values = iter((200, 201))
    monkeypatch.setattr(metrics.time, "monotonic_ns", lambda: next(values))
    payload = bytearray(64)
    metrics.stamp_single_payload(payload, 42, 8)
    assert metrics._HEADER_UNPACK_FROM(payload, 0)[-1] == 200
    metrics.stamp_payload(payload, phase=1, run_id=42, seq=8)
    assert metrics._HEADER_UNPACK_FROM(payload, 0)[-1] == 201


def test_latency_sampler_state_matches_reference(hotpath):
    _, metrics = hotpath

    class ReferenceSampler:
        def __init__(self, cap):
            self.count = 0
            self.sum_ns = 0.0
            self.samples = []
            self._sample_cap = cap
            self._seen = 0
            self._rng = 0xA341316C

        def add(self, latency_ns):
            sample = max(0.0, float(latency_ns))
            self.count += 1
            self.sum_ns += sample
            self._seen += 1
            if self._sample_cap == 0:
                return
            if len(self.samples) < self._sample_cap:
                self.samples.append(sample)
                return
            self._rng = (self._rng * 1664525 + 1013904223) & 0xFFFFFFFF
            slot = self._rng % self._seen
            if slot < self._sample_cap:
                self.samples[slot] = sample

    actual = metrics.LatencySampler(7)
    expected = ReferenceSampler(7)
    for value in [0, 1, -2, 100, *range(8, 40)]:
        actual.add(value)
        expected.add(value)
    assert (actual.count, actual.sum_ns, actual.samples, actual._seen, actual._rng) == (
        expected.count, expected.sum_ns, expected.samples, expected._seen, expected._rng
    )


@pytest.mark.parametrize("field,value", [
    ("magic", 0), ("phase", 2), ("msg_size", 63), ("run_id", 9)
])
def test_receiver_rejects_invalid_headers_before_stop(hotpath, monkeypatch, field, value):
    common, metrics = hotpath
    monkeypatch.setattr(common, "_MEASUREMENT_PART_COUNT", 1)
    payload = bytearray(64)
    metrics.stamp_payload(payload, phase=1, run_id=42, seq=1, sent_ts_ns=100)
    offsets = {"magic": 0, "run_id": 4, "phase": 8, "msg_size": 9}
    formats = {"magic": "<I", "run_id": "<I", "phase": "<B", "msg_size": "<I"}
    struct.pack_into(formats[field], payload, offsets[field], value)

    class Part:
        def __init__(self, data): self.data = data
        def __len__(self): return len(self.data)
        def to_bytes(self): return bytes(self.data)
        def read_into(self, buffer): buffer[:] = self.data[:len(buffer)]

    frames = iter([(Part(payload),), (Part(common.STOP_TOKEN),)])
    monkeypatch.setattr(common, "_require_zlink", lambda: SimpleNamespace(
        RecvFlags=SimpleNamespace(DONT_WAIT=1), RecvError=type("RecvError", (Exception,), {}),
        RecvResult=SimpleNamespace(NO_DATA=0), ZlinkError=type("ZlinkError", (Exception,), {}),
        PollEventFlag=SimpleNamespace(POLLIN=1),
    ))
    monkeypatch.setattr(common, "_recv_storage", lambda _: SimpleNamespace(parts=()))
    poller = SimpleNamespace(close=lambda: None)
    monkeypatch.setattr(common, "new_socket_poller", lambda *_: (poller, []))
    monkeypatch.setattr(common, "safe_poll", lambda *_: 1)
    monkeypatch.setattr(common.time, "monotonic_ns", lambda: 101)

    def recv_into(storage, *, flags):
        storage.parts = next(frames)
        return True

    latencies = []
    count = common.run_one_way_receiver_public_recv(
        SimpleNamespace(recv_into=recv_into), msg_size=64, run_id=42,
        active_end=1.0, received=0, latency_sampler=SimpleNamespace(add=latencies.append),
    )
    assert count == 0
    assert latencies == []


@pytest.mark.parametrize("part_count,parts", [(2, (b"one-part",)), (2, (b"payload", b"tail"))])
def test_receiver_keeps_invalid_part_shape_error(hotpath, monkeypatch, part_count, parts):
    common, _ = hotpath
    monkeypatch.setattr(common, "_MEASUREMENT_PART_COUNT", part_count)
    monkeypatch.setattr(common, "_require_zlink", lambda: SimpleNamespace(
        RecvFlags=SimpleNamespace(DONT_WAIT=1), RecvError=type("RecvError", (Exception,), {}),
        RecvResult=SimpleNamespace(NO_DATA=0), ZlinkError=type("ZlinkError", (Exception,), {}),
        PollEventFlag=SimpleNamespace(POLLIN=1),
    ))
    monkeypatch.setattr(common, "_recv_storage", lambda _: SimpleNamespace(parts=()))
    poller = SimpleNamespace(close=lambda: None)
    monkeypatch.setattr(common, "new_socket_poller", lambda *_: (poller, []))
    monkeypatch.setattr(common, "safe_poll", lambda *_: 1)

    def recv_into(storage, *, flags):
        storage.parts = parts
        return True

    with pytest.raises(RuntimeError, match="invalid one-way application frame shape"):
        common.run_one_way_receiver_public_recv(
            SimpleNamespace(recv_into=recv_into), msg_size=64, run_id=42,
            active_end=1.0, received=0, latency_sampler=SimpleNamespace(add=lambda _: None),
        )
