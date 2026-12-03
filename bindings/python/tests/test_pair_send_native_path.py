# SPDX-License-Identifier: MPL-2.0

import asyncio

import pytest
import zlink

from test_pair_send_builder import pair


class BytesSubclass(bytes):
    pass


class BytesConvertible:
    def to_bytes(self):
        return b"converted"


@pytest.mark.parametrize(
    ("steps", "terminal", "expected", "delegated"),
    [
        ([("message", (b"exact",))], "submit_sync", [b"exact"], False),
        ([("message", (b"",))], "submit_sync", [b""], False),
        ([("message", (BytesSubclass(b"subclass"),))], "submit_sync", [b"subclass"], False),
        ([("message", (bytearray(b"mutable"),))], "submit_sync", [b"mutable"], False),
        ([("message", (memoryview(b"view"),))], "submit_sync", [b"view"], False),
        ([("message", (b"a",)), ("message", (b"b",))], "submit_sync", [b"a", b"b"], False),
        ([("messages", (b"batch",))], "submit_sync", [b"batch"], False),
        ([("message", (b"a",)), ("messages", ())], "submit_sync", [b"a"], False),
        ([("messages", ()), ("message", (b"b",))], "submit_sync", [b"b"], False),
        ([("messages", ([b"a", b"b"],))], "submit_sync", [b"a", b"b"], True),
        ([("message", (b"async",))], "submit", [b"async"], True),
        ([("messages", (bytearray(b"runner"), b""))], "submit_sync", [b"runner", b""], False),
        ([("messages", (memoryview(b"01234")[::2], b"", b"tail"))], "submit_sync",
         [b"024", b"", b"tail"], False),
        ([("messages", (b"head", BytesConvertible()))], "submit_sync",
         [b"head", b"converted"], True),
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
