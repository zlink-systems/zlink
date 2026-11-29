# SPDX-License-Identifier: MPL-2.0

import sys
import ctypes

import pytest
import zlink


def _received(payload):
    context = zlink.create_context()
    sender = zlink.create_pair_socket(context)
    receiver = zlink.create_pair_socket(context)
    received = zlink.create_received()
    sender.options.linger_ms = receiver.options.linger_ms = 0
    sender.options.send_timeout_ms = 1000
    receiver.options.receive_timeout_ms = 1000
    sender.bind("inproc://received-read-into")
    receiver.connect("inproc://received-read-into")
    sender.send().messages(payload, b"").submit_sync()
    assert receiver.recv_into(received)
    return context, sender, receiver, received, received.first_part()


def test_read_into_requires_writable_buffer():
    context, sender, receiver, received, part = _received(b"payload")
    try:
        with pytest.raises(TypeError):
            part.read_into(b"xxxx")
        with pytest.raises(TypeError):
            part.read_into(object())
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()


def test_read_into_validates_offset():
    context, sender, receiver, received, part = _received(b"payload")
    try:
        with pytest.raises(ValueError):
            part.read_into(bytearray(8), -1)
        with pytest.raises(ValueError):
            part.read_into(bytearray(8), len(part) + 1)
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()


def test_read_into_copies_available_bytes_from_offset():
    context, sender, receiver, received, part = _received(b"abcdefgh")
    try:
        short = bytearray(3)
        assert part.read_into(short) == 3
        assert short == b"abc"
        offset_buffer = bytearray(b"........")
        assert part.read_into(offset_buffer, 2) == 6
        assert offset_buffer == b"cdefgh.."
        received.close()
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()

    context, sender, receiver, received, part = _received(b"abcdefgh")
    try:
        target = bytearray(b"!!!!!!!!!!")
        assert part.read_into(target, 3) == 5
        assert target == b"defgh!!!!!"
        assert part.read_into(target, len(part)) == 0
        assert target == b"defgh!!!!!"
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()


def test_read_into_is_snapshot_and_closed_error_matches_to_bytes():
    context, sender, receiver, received, part = _received(b"snapshot")
    target = bytearray(8)
    try:
        assert part.read_into(target) == 8
        received.close()
        assert target == b"snapshot"
        with pytest.raises(Exception) as read_error:
            part.read_into(bytearray(8))
        with pytest.raises(Exception) as bytes_error:
            part.to_bytes()
        assert type(read_error.value) is type(bytes_error.value)
        assert str(read_error.value) == str(bytes_error.value)
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()


def test_read_into_reuses_buffer_without_allocating_blocks():
    context, sender, receiver, received, part = _received(b"h" * 40)
    target = bytearray(40)
    try:
        part.read_into(target)
        counts = (ctypes.c_ssize_t(), ctypes.c_ssize_t())
        counts[0].value = sys.getallocatedblocks()
        count = 1000
        while count:
            part.read_into(target)
            count -= 1
        counts[1].value = sys.getallocatedblocks()
        assert counts[1].value <= counts[0].value
    finally:
        received.close()
        receiver.close()
        sender.close()
        context.close()
