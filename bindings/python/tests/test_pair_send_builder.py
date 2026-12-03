# SPDX-License-Identifier: MPL-2.0

import asyncio
import gc
import weakref

import pytest
import zlink


@pytest.fixture
def pair():
    with (
        zlink.create_context() as context,
        zlink.create_pair_socket(context) as sender,
        zlink.create_pair_socket(context) as receiver,
        zlink.create_received() as received,
    ):
        sender.options.linger_ms = receiver.options.linger_ms = 0
        receiver.options.receive_timeout_ms = 1000
        receiver.bind("inproc://pair-send-builder")
        sender.connect("inproc://pair-send-builder")
        yield sender, receiver, received


def assert_submitted(op):
    for action in (lambda: op.message(b"late"), op.messages, op.submit, op.submit_sync):
        with pytest.raises(zlink.SubmitError) as raised:
            action()
        assert raised.value.result is zlink.SubmitResult.INVALID_STATE
        assert raised.value.internal_errno == 0


@pytest.mark.parametrize("terminal", ["submit", "submit_sync"])
def test_empty_builder_can_be_corrected(pair, terminal):
    sender, receiver, received = pair
    op = sender.send()
    assert op.messages() is op
    with pytest.raises(zlink.SubmitError) as raised:
        getattr(op, terminal)()
    assert raised.value.result is zlink.SubmitResult.INVALID_ARGUMENT
    assert raised.value.internal_errno == 0

    other = sender.send().message(b"other")
    assert op.message(payload=b"") is op
    assert not receiver.recv_into(received, flags=zlink.RecvFlags.DONT_WAIT)
    assert op.submit_sync() is None
    assert_submitted(op)
    assert other.submit_sync() is None
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == [b""]
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == [b"other"]


def test_mutable_and_noncontiguous_payloads_are_read_at_submit(pair):
    sender, receiver, received = pair
    mutable = bytearray(b"before")
    backing = bytearray(b"012345")
    with memoryview(backing)[::2] as view:
        op = sender.send().message(mutable).messages(b"", view).message(b"tail")
        mutable[:] = b"after"
        backing[:] = b"abcdef"
        op.submit_sync()
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == [b"after", b"", b"ace", b"tail"]


def test_invalid_part_fails_at_submit_and_preserves_original(pair):
    sender, receiver, received = pair
    with zlink.Message.from_(b"keep" * 256) as message:
        count = message.ref_count()
        op = sender.send().message(message).message(object())
        with pytest.raises(TypeError, match="data must support the buffer protocol"):
            op.submit_sync()
        assert_submitted(op)
        assert message.ref_count() == count
        assert message.to_bytes() == b"keep" * 256
        assert not receiver.recv_into(received, flags=zlink.RecvFlags.DONT_WAIT)


@pytest.mark.parametrize("payload_kind", ["bytes", "Message"])
def test_builder_uses_current_handle_after_close(pair, payload_kind):
    sender, _, _ = pair
    with zlink.Message.from_(b"keep") as message:
        payload = b"keep" if payload_kind == "bytes" else message
        op = sender.send().message(payload)
        sender.close()
        with pytest.raises(TypeError):
            op.submit_sync()
        assert_submitted(op)
        assert message.to_bytes() == b"keep"


@pytest.mark.parametrize("terminal", ["submit", "submit_sync"])
def test_admission_consumes_message_once(pair, terminal):
    sender, receiver, received = pair

    async def exercise():
        with zlink.Message.from_(b"owned") as message:
            op = sender.send().messages(message, b"")
            if terminal == "submit":
                submission = op.submit()
                assert isinstance(submission, zlink.SendSubmission)
                assert submission.result is zlink.SubmitResult.OK
                assert message.size() == 0
                await submission.admitted
            else:
                assert op.submit_sync() is None
            assert message.size() == 0
            assert_submitted(op)

    asyncio.run(exercise())
    assert receiver.recv_into(received)
    assert received.to_bytes_list() == [b"owned", b""]


def test_async_requires_running_loop_at_submit(pair):
    sender, _, _ = pair
    op = sender.send().message(b"payload")
    with pytest.raises(RuntimeError, match="no running event loop"):
        op.submit()
    assert_submitted(op)


def test_builder_payload_cycle_is_collectible(pair):
    sender, _, _ = pair

    class Payload:
        pass

    payload = Payload()
    payload.op = sender.send().message(payload)
    ref = weakref.ref(payload)
    del payload
    gc.collect()
    assert ref() is None
