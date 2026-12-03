# SPDX-License-Identifier: MPL-2.0

import asyncio

import pytest
import zlink

from test_pair_send_builder import pair


class BytesSubclass(bytes):
    pass


@pytest.mark.parametrize(
    ("steps", "terminal", "expected", "delegated"),
    [
        ([("message", (b"exact",))], "submit_sync", [b"exact"], False),
        ([("message", (b"",))], "submit_sync", [b""], False),
        ([("message", (BytesSubclass(b"subclass"),))], "submit_sync", [b"subclass"], True),
        ([("message", (bytearray(b"mutable"),))], "submit_sync", [b"mutable"], True),
        ([("message", (memoryview(b"view"),))], "submit_sync", [b"view"], True),
        ([("message", (b"a",)), ("message", (b"b",))], "submit_sync", [b"a", b"b"], True),
        ([("messages", (b"batch",))], "submit_sync", [b"batch"], True),
        ([("message", (b"a",)), ("messages", ())], "submit_sync", [b"a"], True),
        ([("messages", ()), ("message", (b"b",))], "submit_sync", [b"b"], True),
        ([("messages", ([b"a", b"b"],))], "submit_sync", [b"a", b"b"], True),
        ([("message", (b"async",))], "submit", [b"async"], True),
    ],
)
def test_pair_send_native_terminal_selection(pair, monkeypatch, steps, terminal, expected, delegated):
    sender, receiver, received = pair
    bridge = sender._submit_send
    calls = []

    def record(payload, synchronous):
        calls.append(synchronous)
        return bridge(payload, synchronous)

    monkeypatch.setattr(sender, "_submit_send", record)
    op = sender.send()
    assert isinstance(op, zlink.SendOp)
    assert type(op).__module__ == "zlink._native._zlink_native"
    for name, args in steps:
        assert getattr(op, name)(*args) is op

    async def exercise():
        if terminal == "submit":
            submission = op.submit()
            assert submission.result is zlink.SubmitResult.OK
            await submission.admitted
        else:
            assert op.submit_sync() is None

    asyncio.run(exercise())
    assert calls == ([terminal == "submit_sync"] if delegated else [])
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == expected
