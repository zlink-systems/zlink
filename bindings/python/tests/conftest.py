from pathlib import Path
import sys

import pytest


ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"

if str(SRC) not in sys.path:
    sys.path.insert(0, str(SRC))


@pytest.fixture
def pair():
    import zlink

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
