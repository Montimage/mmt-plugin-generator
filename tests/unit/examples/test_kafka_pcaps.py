"""The Kafka example's synthetic captures (#193, extended by #201).

They are generated, never recorded: ``examples/kafka/tests/make_pcaps.py``
must rewrite the committed captures byte for byte, so the capture bytes stay
reviewable through the script and the committed files stay reproducible.
The lab capture under ``tests/recorded/`` is the opposite: it is recorded
once from a Kafka 3.9.1 broker and checked in, so the unit test only pins
its manifest hash (``validate_recorded.py`` re-verifies it).
"""

from __future__ import annotations

import importlib.util
import struct
import subprocess
import sys
from pathlib import Path
from types import ModuleType

REPO = Path(__file__).resolve().parents[3]
PROJECT = REPO / "examples" / "kafka"
NAMES = (
    "kafka-produce-fetch-metadata.pcap",
    "kafka-consumer-group.pcap",
    "kafka-error-response.pcap",
    "negative-controls.pcap",
)


def _module() -> ModuleType:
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
    two segments that cut just inside the request body."""
    data = (PROJECT / "tests" / "pcaps" / "kafka-produce-fetch-metadata.pcap").read_bytes()
    for client_id in (b"synthetic-producer", b"synthetic-consumer", b"synthetic-admin"):
        assert client_id in data
    for topic in (b"metrics", b"events", b"logs"):
        assert topic in data
    # The Produce request is cut in two on the wire just inside the
    # request body, after the request header and the null transactional
    # id: the client id stays whole in the first segment, so check the
    # split point instead -- each half of the request appears on its own.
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


def test_the_consumer_group_capture_carries_the_flexible_exchange() -> None:
    """The flexible consumer-group capture (#201) carries the ApiVersions
    v4 handshake, the group/offset requests and the Metadata v12 error,
    exactly as the helpers pack them: compact lengths and tagged buffers."""
    module = _module()
    data = (PROJECT / "tests" / "pcaps" / "kafka-consumer-group.pcap").read_bytes()
    frames = [
        module.api_versions_request_v4(20, "synthetic-cli"),
        module.api_versions_response_v4(20),
        module.find_coordinator_request_v3(21, "synthetic-cli", "lab-group"),
        module.join_group_request_v9(22, "synthetic-cli", "lab-group", "synthetic-member"),
        module.sync_group_request_v5(23, "synthetic-cli", "lab-group", "synthetic-member"),
        module.offset_fetch_request_v9(24, "synthetic-cli", "lab-group", "lab-events"),
        module.produce_request_v11(25, "synthetic-producer", "lab-events", None),
        module.fetch_request_v17(26, "synthetic-cli", 0x0102),
        module.offset_commit_request_v9(27, "synthetic-cli", "lab-group", "lab-events"),
        module.heartbeat_request_v4(28, "synthetic-cli", "lab-group", "synthetic-member"),
        module.metadata_request_v12(29, "synthetic-cli", ["ghost"]),
        module.metadata_response_v12(29, [("ghost", 3)]),
        module.leave_group_request_v5(30, "synthetic-cli", "lab-group", "synthetic-member"),
    ]
    for payload in frames:
        assert payload in data


def test_produce_response_v11_record_errors_is_an_empty_non_null_compact_array() -> None:
    """record_errors is non-nullable in ProduceResponse v11: its empty
    compact array is length-plus-one 1 (byte 52), never null (byte 0)."""
    module = _module()
    payload = module.produce_response_v11(25, "lab-events")
    # In this deterministic packing, byte 52 is the first partition entry's
    # record_errors, after its index, error_code and three int64 fields.
    assert payload[52] == 1
    assert payload[53] == 0  # error_message is the nullable field after it


def test_the_negative_capture_carries_malformed_flexible_controls() -> None:
    """The negative capture carries a truncated flexible Fetch and a
    malformed compact varint: the strict classifier must reject both even
    though their headers are well-formed flexible request headers."""
    data = (PROJECT / "tests" / "pcaps" / "negative-controls.pcap").read_bytes()
    module = _module()
    # The FetchRequest v17 cut before its rack_id and root tagged buffer.
    truncated = module.fetch_request_v17(7, "synthetic-client", 0x0102)[:-3]
    assert truncated in data
    # An unterminated varint where the compact topics count starts.
    body = struct.pack("!iiibii", 500, 1, 1048576, 0, 0, 0)
    body += b"\xff\xff\xff\xff\xff\x0f"
    malformed = module.flex_request(1, 17, 8, "synthetic-client", body)
    assert malformed in data
    # The trailing-byte control: the same FetchRequest v17 with its
    # declared frame length bumped by one and one extra byte appended —
    # the exact wire bytes are present so the control is real.
    good = module.fetch_request_v17(9, "synthetic-client", 0x0102)
    stretched = struct.pack("!i", struct.unpack("!i", good[:4])[0] + 1) + good[4:] + b"\x00"
    assert stretched in data
    assert good[4:] in stretched  # the body is byte-for-byte the valid request's


def test_the_recorded_lab_capture_matches_its_manifest() -> None:
    """The recorded Kafka 3.9.1 lab capture is pinned by its manifest's
    SHA-256 and carries the required api keys (validate_recorded.py is the
    check script; this test asserts the manifest hash only, no docker)."""
    import hashlib
    import json

    manifest = json.loads((PROJECT / "tests" / "recorded" / "manifest.json").read_text())
    for name, entry in manifest["captures"].items():
        pcap = PROJECT / "tests" / "recorded" / name
        assert hashlib.sha256(pcap.read_bytes()).hexdigest() == entry["sha256"]
