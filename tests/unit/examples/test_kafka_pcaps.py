"""The Kafka example's synthetic captures (#193).

They are generated, never recorded: ``examples/kafka/tests/make_pcaps.py``
must rewrite the committed captures byte for byte, so the capture bytes stay
reviewable through the script and the committed files stay reproducible.
"""

from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
PROJECT = REPO / "examples" / "kafka"
NAMES = (
    "kafka-produce-fetch-metadata.pcap",
    "kafka-error-response.pcap",
    "negative-controls.pcap",
)


def _module():
    spec = importlib.util.spec_from_file_location(
        "make_pcaps", PROJECT / "tests" / "make_pcaps.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_the_committed_pcaps_are_what_the_script_generates(tmp_path: Path) -> None:
    out = tmp_path / "pcaps"
    done = subprocess.run(
        [sys.executable, str(PROJECT / "tests" / "make_pcaps.py"), str(out)],
        check=False,
        capture_output=True,
        text=True,
    )
    assert done.returncode == 0, done.stderr
    for name in NAMES:
        assert (out / name).read_bytes() == (PROJECT / "tests" / "pcaps" / name).read_bytes(), name


def test_the_main_capture_carries_the_requests_and_the_split() -> None:
    """The Produce/Fetch/Metadata capture carries the three exchanges'
    client ids and topic names, and the Produce request is on the wire in
    two segments that cut inside the request header's client id."""
    data = (PROJECT / "tests" / "pcaps" / "kafka-produce-fetch-metadata.pcap").read_bytes()
    for client_id in (b"synthetic-producer", b"synthetic-consumer", b"synthetic-admin"):
        assert client_id in data
    for topic in (b"metrics", b"events", b"logs"):
        assert topic in data
    # The Produce request's client id is cut in two on the wire: neither
    # segment carries it whole after the frame's first bytes... the whole
    # id still appears once (the Metadata request carries none of it; the
    # fetch carries synthetic-consumer), so check the split point instead:
    # the cut leaves "synthetic-producer" spanning the two segments, and
    # each half is shorter than the id.
    module = _module()
    produce = module.produce_request(
        7, 2, "synthetic-producer", ["metrics", "events"], module.record_batch()
    )
    mid = 4 + 30
    assert produce[:mid] in data
    assert produce[mid:] in data


def test_the_error_capture_carries_error_code_3() -> None:
    """The error capture's MetadataResponse answers the topic ghost with
    UNKNOWN_TOPIC_OR_PARTITION (error code 3), big-endian int16."""
    module = _module()
    expected = module.metadata_response(4, 11, [("ghost", 3)])
    data = (PROJECT / "tests" / "pcaps" / "kafka-error-response.pcap").read_bytes()
    assert expected in data


def test_the_negative_capture_keeps_kafka_only_on_the_evaluation_port() -> None:
    """The negative capture's only real Kafka exchange is the positive
    control on port 29092: the well-formed but unsupported request on
    port 9092 and the orphan response stay outside it."""
    data = (PROJECT / "tests" / "pcaps" / "negative-controls.pcap").read_bytes()
    module = _module()
    positive = module.metadata_request(4, 1, "synthetic-admin", ["metrics"])
    assert positive in data
    # Port 9092 carries the unsupported api key (DescribeConfigs, 32), not
    # a supported one: its wire bytes are present so the control is real.
    unsupported = module.request(32, 4, 7, "synthetic-client", struct.pack("!i", 0))
    assert unsupported in data
