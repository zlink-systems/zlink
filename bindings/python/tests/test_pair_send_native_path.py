# SPDX-License-Identifier: MPL-2.0

import asyncio
from concurrent.futures import ThreadPoolExecutor
import ctypes
import errno
from threading import Event
from unittest.mock import patch

import pytest
import zlink

from zlink._runtime.sockets.socket_base_impl import _ManagedSendOp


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

    def record(target, payload, synchronous):
        calls.append(synchronous)
        return bridge(target, payload, synchronous)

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


@pytest.mark.parametrize(
    "make_op", [lambda sender: sender.send(), _ManagedSendOp], ids=["native", "python"]
)
def test_pair_send_message_accepts_empty_vectorcall_kwnames(pair, make_op):
    sender, receiver, received = pair
    op = make_op(sender)
    vectorcall = ctypes.PYFUNCTYPE(
        ctypes.py_object, ctypes.py_object, ctypes.POINTER(ctypes.py_object),
        ctypes.c_size_t, ctypes.py_object,
    )(("PyObject_Vectorcall", ctypes.pythonapi))
    args = (ctypes.py_object * 1)(b"payload")

    # Python-level calls with **{} need not pass an empty tuple to vectorcall.
    assert vectorcall(op.message, args, 1, ()) is op
    assert op.submit_sync() is None
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == [b"payload"]


def test_pair_send_native_projects_core_backpressure():
    with (
        zlink.create_context() as context,
        zlink.create_pair_socket(context) as sender,
        patch.object(sender, "_submit_send", wraps=sender._submit_send) as bridge,
    ):
        sender.options.linger_ms = 0
        sender.options.send_timeout_ms = 0
        sender.bind("inproc://pair-send-native-without-peer")

        with pytest.raises(zlink.SubmitError) as raised:
            sender.send().messages(bytearray(b"payload"), b"").submit_sync()

        assert raised.value.result is zlink.SubmitResult.BACKPRESSURED
        assert raised.value.internal_errno == errno.EAGAIN
        bridge.assert_not_called()


def test_pair_send_native_close_races_with_submit():
    class PausedBuffer(bytearray):
        def to_bytes(self):
            # The builder has captured the Core handle before converting buffers.
            converting.set()
            assert resume.wait(5)
            return self

    with zlink.create_context() as context, ThreadPoolExecutor(max_workers=1) as worker:
        for iteration in range(100):
            converting = Event()
            resume = Event()
            with zlink.create_pair_socket(context) as sender:
                sender.options.linger_ms = 0
                sender.options.send_timeout_ms = 0
                sender.bind(f"inproc://pair-send-native-close-{iteration}")
                op = sender.send().messages(PausedBuffer(b"payload"), b"")
                result = worker.submit(op.submit_sync)
                try:
                    assert converting.wait(5), iteration
                    assert sender.close() is None, iteration
                finally:
                    resume.set()

                with pytest.raises(zlink.SubmitError) as raised:
                    result.result(timeout=5)
                assert raised.value.result is zlink.SubmitResult.TERMINATED, iteration
                assert raised.value.internal_errno == getattr(errno, "ESHUTDOWN", errno.ENOTCONN), iteration
