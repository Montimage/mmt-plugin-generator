"""The examples (plan T5.1, #28: "CI builds and tests every ported
example"; the WebSocket example, #40; the OCPP 1.6-J example, #41; the
Modbus/TCP example, #183; the PostgreSQL example, #192; the S7comm extension
example, #184; the MQTT extension example, #185; the batch-3 examples,
#178-#181) against a real
mmt-dpi SDK.

Each ``examples/<name>/`` project is copied, without its ``build/``, to a
temporary directory, then: ``validate --sdk`` passes, with its parents
found in the SDK (``parents-exist``) or none declared; ``build`` compiles
it with the hardened ``-Wall -Wextra -Werror`` flags without regenerating
(the committed ``generated/`` is up to date); and ``test --sanitize`` passes
every packet test, also under ASan and UBSan with truncated and random
packets, and the run of each example's ``through`` test through its real
parent. With that parent's classification removed (the generated
``classify`` taken out of ``plugin.yaml``) or wrong (the hook's function
attached to another protocol, or a wrong ``classify`` offset), only that
run fails. The WebSocket and OCPP examples' session tests (#99) run their
TCP sessions packet by packet, since their state spans segments, and an
OCPP session runs next to the WebSocket example's plugin through the
harness that ``test`` built. The SDK is an extracted mmt-dpi package, a
private prefix (never ``/opt/mmt``), as for
``tests/unit/packettest/test_sdk.py``::

    MMT_GOLDEN_SDK=<dir>/opt/mmt MMT_GOLDEN_CC=gcc uv run pytest tests/unit/examples/test_sdk.py

Without ``MMT_GOLDEN_SDK`` the tests skip, unless
``MMT_REQUIRE_GOLDEN_COMPILE=1`` (CI's "Generated code" job) makes them fail.
The WebSocket, OCPP, Modbus, MQTT extension and s7comm_ext examples pin
profile 1.11.0 (#96: OCPP is a child of WebSocket; #183, #184 and #185),
so against an older SDK (CI's v1.10.2 legs) their tests skip.
"""

from __future__ import annotations

import json
import math
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path
from typing import Any

import pytest

from mmt_plugin.cli import main
from mmt_plugin.sdk.detect import read_version
from mmt_plugin.sdk.profile import DATA_TYPE_GROUP
from mmt_plugin.sdk.resolve import find_bundled, resolve_profile
from mmt_plugin.testing import harness
from mmt_plugin.testing.packets import PacketTest, harness_lengths
from mmt_plugin.testing.session import Connection, SessionTest, build_frames, load_test

from .test_examples import example_plugins, profile_of

SDK_ENV = "MMT_GOLDEN_SDK"
CC_ENV = "MMT_GOLDEN_CC"
REQUIRE_ENV = "MMT_REQUIRE_GOLDEN_COMPILE"
REPO = Path(__file__).resolve().parents[3]
EXAMPLES = REPO / "examples"
NAMES = sorted(p.parent.name for p in EXAMPLES.glob("*/plugin.yaml"))

#: The examples that declare no parent (examples/README.md, "The ports";
#: dns_answers extends mmt-dpi's dns instead, "US26 batch 3", and mqtt_ext
#: and s7comm_ext extend mmt-dpi's mqtt and s7comm).
NO_PARENT = {
    "cotp",
    "dns_answers",
    "ethernet",
    "mqtt_ext",
    "s7com",
    "s7comm_ext",
    "topo_ind_sch",
}
PARENTED = sorted(set(NAMES) - NO_PARENT)
#: The examples whose parent hook (src/<label>_impl.c) attaches the protocol,
#: and another parent for it: the frame's never reaches the function there.
#: OCPP's hook also attaches it under websocket_example (#96), with the
#: deferred call: ``DEFERRED`` breaks that one.
HOOKED = {
    "dcerpc": ("PROTO_TCP", "PROTO_UDP"),
    "ldap": ("PROTO_TCP", "PROTO_UDP"),
    "modbus": ("PROTO_TCP", "PROTO_UDP"),
    "mongodb": ("PROTO_TCP", "PROTO_UDP"),
    "tcp": ("PROTO_IP", "PROTO_IPV6"),
    "kafka": ("PROTO_TCP", "PROTO_UDP"),
    "ocpp": ("PROTO_TCP", "PROTO_UDP"),
    "postgresql": ("PROTO_TCP", "PROTO_UDP"),
    "smtp": ("PROTO_TCP", "PROTO_UDP"),
    "snmp": ("PROTO_UDP", "PROTO_TCP"),
    "tftp": ("PROTO_UDP", "PROTO_TCP"),
    "tpkt": ("PROTO_TCP", "PROTO_UDP"),
    "websocket": ("PROTO_TCP", "PROTO_UDP"),
}
DEFERRED = (
    "register_classification_function_with_parent_protocol_deferred(OC_PROTO_WEBSOCKET,",
    "register_classification_function_with_parent_protocol_deferred(PROTO_UDP,",
)
#: The examples with two parents, each with its run through it.
TWO_PARENTS = {"ocpp"}
_TYPES = {
    c.name
    for c in resolve_profile("1.10.2", {}, None, None).profile.constants
    if c.group == DATA_TYPE_GROUP
}


def _skip_or_fail(why: str) -> None:
    if os.environ.get(REQUIRE_ENV) == "1":
        pytest.fail(f"{REQUIRE_ENV}=1 but {why}")
    pytest.skip(why)


def _sdk() -> Path:
    prefix = os.environ.get(SDK_ENV, "")
    if not prefix:
        _skip_or_fail(f"{SDK_ENV} is not set (an extracted mmt-dpi prefix)")
    return Path(prefix)


def _version(text: str) -> tuple[int, ...]:
    return tuple(int(x) for x in text.split("."))


def _require_profile(name: str) -> None:
    """Skip an example whose pinned profile is newer than the SDK's: the
    WebSocket, OCPP, Modbus, MQTT extension and s7comm_ext examples need
    mmt-dpi 1.11.0 (#96, #183, #184 and #185), and CI's v1.10.2 legs run
    the other examples."""
    pinned = profile_of(name)
    version = read_version(str(_sdk()))
    bundled = None if version is None else find_bundled(version)
    if bundled is not None and _version(bundled) < _version(pinned):
        pytest.skip(f"mmt-dpi {version}: examples/{name} pins profile {pinned}")


def _load(project: Path, path: Path) -> PacketTest | SessionTest:
    """A test of the project, its ``through`` reading the project's plugins."""
    return load_test(path, path.name, _TYPES, example_plugins(project, _TYPES))


def _cc() -> str:
    cc = os.environ.get(CC_ENV, "gcc")
    if shutil.which(cc) is None:
        _skip_or_fail(f"{cc} is not installed")
    return cc


def _json(capsys: pytest.CaptureFixture[str], *argv: str) -> tuple[int, dict[str, Any]]:
    code = main(["--json", *argv])
    doc: dict[str, Any] = json.loads(capsys.readouterr().out)
    return code, doc


def _stages(doc: dict[str, Any]) -> dict[str, str]:
    return {s["name"]: s["status"] for s in doc["result"]["stages"]}


#: The example projects each example's plugin.yaml names under ``plugins``.
PLUGINS = {"ocpp": ("websocket",)}


def _copy(tmp_path: Path, name: str) -> Path:
    """A copy of the example in ``tmp_path``, without its ``build/``, next
    to a copy of each project its ``plugins`` names (#96: OCPP's parent,
    ../websocket)."""
    for each in (*PLUGINS.get(name, ()), name):
        if not (tmp_path / each).exists():
            shutil.copytree(
                EXAMPLES / each, tmp_path / each, ignore=shutil.ignore_patterns("build")
            )
    return tmp_path / name


@pytest.fixture
def project(
    request: pytest.FixtureRequest, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> Path:
    """A copy of the example, the current directory; no host plugin
    directory and no profile from the environment."""
    sdk, _ = _sdk(), _cc()
    name: str = request.param
    _require_profile(name)
    copy = _copy(tmp_path, name)
    monkeypatch.chdir(copy)
    monkeypatch.delenv("MMT_PLUGIN_SDK_PROFILE", raising=False)
    # validate reads the SDK's own plugins; the harness sets its own directory.
    monkeypatch.setenv("MMT_DPI_PLUGINS_DIR", str(sdk / "plugins"))
    return copy


def _runs(project: Path) -> tuple[int, int]:
    """The runs of a project's tests: each one, and each ``through``; and the
    packets ``--sanitize --fuzz-count 100`` runs."""
    tests = [_load(project, p) for p in (project / "tests").glob("*.yaml")]
    packets = [t for t in tests if isinstance(t, PacketTest)]
    runs = len(tests) + sum(1 for t in packets if t.through is not None)
    fuzzed = 101 * (runs - (len(tests) - len(packets)))
    for test in tests:
        if isinstance(test, SessionTest):
            n = len(build_frames(test))
            fuzzed += n * (1 + math.ceil(100 / n))
    return runs, fuzzed


def test_every_example_is_tested() -> None:
    assert len(NAMES) == 29
    assert set(NAMES) >= NO_PARENT
    assert set(HOOKED) < set(PARENTED)
    assert set(HOOKED) > TWO_PARENTS


@pytest.mark.parametrize("project", NAMES, indirect=True)
def test_the_example_validates_builds_and_passes_its_packet_tests(
    project: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    sdk, cc = str(_sdk()), _cc()

    code, doc = _json(capsys, "validate", "--sdk", sdk)
    assert code == 0, doc["error"]
    checks = {c["id"]: c["status"] for c in doc["result"]["checks"]}
    assert checks["id-free"] == checks["name-free"] == "pass", checks
    # mmtp_ocpp_example.so sorts before mmtp_websocket_example.so, its
    # parent's: a warning on 1.11.0, whose deferred call the hook makes (#96).
    load_order = "warn" if project.name == "ocpp" else "pass"
    assert checks["load-order"] == load_order, checks
    assert checks["parents-exist"] == ("skip" if project.name in NO_PARENT else "pass"), checks

    code, doc = _json(capsys, "build", "--sdk", sdk, "--cc", cc)
    assert code == 0, (doc["error"], doc["diagnostics"])
    # The committed generated/ is this SDK's generation: build compiles it as it is.
    assert _stages(doc) == {
        "generate": "up-to-date",
        "compile": "ran",
        "hooks": "ran",
        "link": "ran",
    }

    code, doc = _json(
        capsys, "test", "--sdk", sdk, "--cc", cc, "--sanitize", "--fuzz-count", "100"
    )
    assert code == 0, (doc["error"], doc["result"] and doc["result"]["packets"])
    result = doc["result"]
    runs, fuzzed = _runs(project)
    assert result["summary"] == {"total": runs, "passed": runs, "failed": 0, "skipped": 0}
    packets = [p for p in result["packets"] if "session" not in p]
    assert all(p["attributes"] > 0 for p in packets), result["packets"]
    through = [p for p in result["packets"] if "through" in p]
    parents = 0 if project.name in NO_PARENT else 2 if project.name in TWO_PARENTS else 1
    assert len(through) == parents, result["packets"]
    assert result["sanitize"] == {"seed": 0, "count": fuzzed, "crashes": []}
    # The build stage also builds the projects that plugins: names (OCPP's parent).
    assert [p["build"] for p in result["plugins"]] == ["ran"] * len(PLUGINS.get(project.name, ()))
    assert _stages(doc) == {
        "build": "ran" if project.name in PLUGINS else "up-to-date",
        "harness": "ran",
        "packets": "ran",
        "sanitize": "ran",
        "bench": "skipped",
    }


def _write_pcap(path: Path, frames: list[bytes]) -> None:
    """A classic Ethernet pcap of ``frames``, one millisecond apart."""
    with path.open("wb") as f:
        f.write(struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for i, frame in enumerate(frames):
            sec = 1_700_000_000 + i // 1000
            usec = (i % 1000) * 1000
            f.write(struct.pack("<IIII", sec, usec, len(frame), len(frame)))
            f.write(frame)


@pytest.mark.parametrize("project", ["mqtt_ext"], indirect=True)
def test_mqtt_ext_parsing_stops_before_ethernet_padding(
    project: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """A short TCP segment's Ethernet padding is not MQTT payload (#185)."""
    sdk, cc = str(_sdk()), _cc()
    code, doc = _json(capsys, "build", "--sdk", sdk, "--cc", cc)
    assert code == 0, (doc["error"], doc["diagnostics"])

    frames: list[bytes] = []
    connection = Connection(frames, bytes([198, 18, 0, 33]), 49302, 1883)
    connection.open()
    segment = connection.client(bytes.fromhex("30 03 00 01"))
    assert len(frames[segment]) == 60  # four payload bytes, then zero padding

    capture = tmp_path / "mqtt-padding.pcap"
    out = tmp_path / "padding-eval"
    _write_pcap(capture, frames)
    script = REPO / "skills" / "mmt-plugin-generator" / "scripts" / "pcap_eval.py"
    done = subprocess.run(
        [
            sys.executable,
            str(script),
            "--sdk",
            sdk,
            "--plugin",
            str(project / "build" / "mmtp_mqtt_ext_example.so"),
            "--label",
            "mqtt",
            "--parent",
            "tcp:dport=1883",
            "--capture",
            str(capture),
            "--out",
            str(out),
            "--cc",
            cc,
            "--synthetic",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, (done.stdout, done.stderr)
    report = json.loads((out / "report.json").read_text())
    assert report["verdict"] == "PASS", report

    plugin = json.loads((out / "plugin.json").read_text())
    assert plugin["paths"]["meta.ethernet.ip.tcp.mqtt"] > 0
    attributes = plugin["attributes"]
    assert attributes["topic"]["present"] == 0
    assert attributes["packet_type"]["values"] == {"3": 1}
    assert attributes["remaining_length"]["values"] == {"3": 1}


@pytest.mark.parametrize("project", ["postgresql"], indirect=True)
def test_postgresql_copy_reassembly_survives_a_capture_truncated_segment(
    project: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """The committed ``postgresql-truncated-copy.pcap`` (#192): one COPY
    segment's 997 payload bytes on the wire are captured only for their
    first 600, the hole entirely inside one CopyData message. The stream
    must stay aligned across it: the COPY 1000 completion is read, the copy
    byte count reaches the stream's whole 13893 payload bytes (the hole's
    CopyData positions count as the wire bytes they are) and the CREATE
    ROLE after the COPY still completes. tshark is not the reference here:
    its own reassembly breaks on the same hole, so the check is the
    plugin's values, not a drift comparison."""
    sdk, cc = str(_sdk()), _cc()
    code, doc = _json(capsys, "build", "--sdk", sdk, "--cc", cc)
    assert code == 0, (doc["error"], doc["diagnostics"])

    capture = project / "tests" / "pcaps" / "postgresql-truncated-copy.pcap"
    out = tmp_path / "truncated-eval"
    script = REPO / "skills" / "mmt-plugin-generator" / "scripts" / "pcap_eval.py"
    done = subprocess.run(
        [
            sys.executable,
            str(script),
            "--sdk",
            sdk,
            "--plugin",
            str(project / "build" / "mmtp_postgresql_example.so"),
            "--label",
            "postgresql_example",
            "--parent",
            "tcp:dport=55432",
            "--capture",
            str(capture),
            "--out",
            str(out),
            "--cc",
            cc,
            "--synthetic",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, (done.stdout, done.stderr)
    report = json.loads((out / "report.json").read_text())
    assert report["verdict"] == "PASS", report

    plugin = json.loads((out / "plugin.json").read_text())
    attributes = plugin["attributes"]
    assert attributes["command_tag"]["values"]["COPY 1000"] == 1
    assert attributes["command_tag"]["values"]["CREATE ROLE"] == 1
    assert attributes["command_rows"]["values"]["1000"] == 1

    # The per-frame dump: the session's copy byte count reaches the stream's
    # whole 13893 payload bytes, and so does the sum of the per-frame copy
    # contributions — the truncated frame's 397 uncaptured bytes counted as
    # the wire bytes they are (without them the sum would be 13496).
    rows = [json.loads(line) for line in (out / "frames.jsonl").read_text().splitlines()]
    totals = [
        int(row["attributes"]["copy_total_bytes"])
        for row in rows
        if "copy_total_bytes" in row["attributes"]
    ]
    assert totals and max(totals) == 13893, totals
    contributions = sum(
        int(row["attributes"]["copy_bytes"]) for row in rows if "copy_bytes" in row["attributes"]
    )
    assert contributions == 13893, rows


@pytest.mark.parametrize("project", ["postgresql"], indirect=True)
def test_postgresql_holed_messages_report_no_unproven_strings(
    project: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """The committed ``postgresql-holed-messages.pcap`` (#192): one frame is
    capture-truncated inside a simple query's leading keyword (the wire
    keyword is SELECT, the capture keeps only SEL of it) and one inside a
    CommandComplete's row digits (the wire tag is COPY 1000, the capture
    keeps only COPY 10 of it, neither the rest of the digits nor the NUL).
    Neither message's body-derived strings are provably complete, so nothing
    may be reported for them — never the shorter prefix — while their
    header-derived message type and length still are, and the complete
    messages past the holes are read because the holes lie inside their
    messages. tshark is not the reference here: its own reassembly breaks
    on the same holes, so the check is the plugin's values."""
    sdk, cc = str(_sdk()), _cc()
    code, doc = _json(capsys, "build", "--sdk", sdk, "--cc", cc)
    assert code == 0, (doc["error"], doc["diagnostics"])

    capture = project / "tests" / "pcaps" / "postgresql-holed-messages.pcap"
    out = tmp_path / "holed-eval"
    script = REPO / "skills" / "mmt-plugin-generator" / "scripts" / "pcap_eval.py"
    done = subprocess.run(
        [
            sys.executable,
            str(script),
            "--sdk",
            sdk,
            "--plugin",
            str(project / "build" / "mmtp_postgresql_example.so"),
            "--label",
            "postgresql_example",
            "--parent",
            "tcp:dport=55432",
            "--capture",
            str(capture),
            "--out",
            str(out),
            "--cc",
            cc,
            "--synthetic",
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, (done.stdout, done.stderr)
    report = json.loads((out / "report.json").read_text())
    assert report["verdict"] == "PASS", report

    plugin = json.loads((out / "plugin.json").read_text())
    attributes = plugin["attributes"]
    # Only the complete messages past the holes report their strings: no
    # SEL or SELECT from the holed query, no COPY 10 or COPY 1000 (and no
    # row count 10 or 1000) from the holed completion.
    assert attributes["query_keyword"]["values"] == {"INSERT": 1}
    assert attributes["command_tag"]["values"] == {"INSERT 0 1": 1, "UPDATE 5": 1}
    assert attributes["command_rows"]["values"] == {"1": 1, "5": 1}

    # The per-frame dump: the holed query (its wire length is 41) and the
    # holed completion (14) still report their header-derived message type
    # and length, but neither body-derived string.
    rows = [json.loads(line) for line in (out / "frames.jsonl").read_text().splitlines()]
    (holed_query,) = [r for r in rows if r["attributes"].get("message_length") == "41"]
    assert holed_query["attributes"]["message_type"] == "Simple query"
    assert "query_keyword" not in holed_query["attributes"], holed_query
    (holed_command,) = [r for r in rows if r["attributes"].get("message_length") == "14"]
    assert holed_command["attributes"]["message_type"] == "Command complete"
    assert "command_tag" not in holed_command["attributes"], holed_command
    assert "command_rows" not in holed_command["attributes"], holed_command


def _break_parent(project: Path, how: str) -> None:
    """Remove the example's parent classification, or make it wrong."""
    if how in ("hook", "deferred"):
        impl = next((project / "src").glob("*_impl.c"))
        old, new = HOOKED[project.name]
        call = f"register_classification_function_with_parent_protocol({old},"
        if how == "deferred":
            call, broken = DEFERRED
        else:
            broken = call.replace(old, new)
        text = impl.read_text()
        assert text.count(call) == 1, impl
        impl.write_text(text.replace(call, broken))
        return
    model = project / "plugin.yaml"
    text = model.read_text()
    if how == "removed":
        broken = re.sub(r"\n    classify:\n(?:      .*\n)+", "\n", text, count=1)
    else:  # the protocol starts at the parent's own first byte
        broken = re.sub(
            r"(\n    classify:\n(?:      .*\n)*?)      offset: \d+\n",
            r"\1      offset: 0\n",
            text,
            count=1,
        )
    assert broken != text, model
    model.write_text(broken)


@pytest.mark.parametrize(
    ("project", "how"),
    [(n, "hook" if n in HOOKED else "removed") for n in PARENTED]
    + [("dns", "offset"), ("ocpp", "deferred")],
    indirect=["project"],
)
def test_only_the_run_through_the_parent_fails_when_its_classification_breaks(
    project: Path, how: str, capsys: pytest.CaptureFixture[str]
) -> None:
    sdk, cc = str(_sdk()), _cc()
    _break_parent(project, how)
    code, doc = _json(capsys, "test", "--sdk", sdk, "--cc", cc)
    assert code == 6, (doc["error"], doc["result"] and doc["result"]["packets"])
    assert doc["error"]["code"] == "test.packet-failed"
    # The run through the parent fails; so do the session tests, which run
    # through it too (#99), but none of the packets the harness attaches.
    failed = [p for p in doc["result"]["packets"] if p["status"] != "pass"]
    assert [p for p in failed if "session" not in p] == failed[:1], doc["result"]["packets"]
    assert "through" in failed[0], doc["result"]["packets"]
    sessions = [p for p in failed if "session" in p]
    has_sessions = project.name in (
        "dcerpc",
        "kafka",
        "modbus",
        "ocpp",
        "postgresql",
        "smtp",
        "websocket",
    )
    assert bool(sessions) == has_sessions, failed
    for session in sessions:
        # Its packets of the plugin's are not classified any more.
        assert {(f["attribute"], f["actual"]) for f in session["failures"]} == {
            ("<protocol>", "not classified")
        }, session
    first = failed[0]["failures"][0]
    if how == "offset":
        assert first == {
            "attribute": "<parent>",
            "expected": "udp at offset 42",
            "actual": "udp at offset 34",
        }
    else:
        assert (first["attribute"], first["actual"]) == ("<protocol>", "not classified")
    if project.name in TWO_PARENTS:
        # Each parent fails alone (#96): its run, and the sessions through it
        # that have packets of the plugin's.
        parent = "websocket_example" if how == "deferred" else "tcp"
        assert failed[0]["through"].split(":")[0] == parent, failed[0]
        assert {p["id"] for p in sessions} == {
            t.id
            for t in _session_tests(project)
            if t.through.proto == parent
            and any(s.kind == "segment" and s.expect is not None for s in t.steps)
        }


# --- session tests -------------------------------------------------------------------

#: RFC 6455 section 1.2's opening handshake (the shared TCP test below).
_WS_REQUEST = (
    b"GET /chat HTTP/1.1\r\nHost: server.example.com\r\nUpgrade: websocket\r\n"
    b"Connection: Upgrade\r\nSec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
    b"Origin: http://example.com\r\nSec-WebSocket-Protocol: chat, superchat\r\n"
    b"Sec-WebSocket-Version: 13\r\n\r\n"
)
_WS_ANSWER = (
    b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    b"Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\nSec-WebSocket-Protocol: chat\r\n\r\n"
)
_WS_KEY = bytes.fromhex("37fa213d")
_HELLO = b"Hello"


def _masked(header: bytes, payload: bytes) -> bytes:
    """A client frame: ``header`` (its MASK bit set), section 5.7's key, the
    payload masked with it (RFC 6455 section 5.3)."""
    return header + _WS_KEY + bytes(b ^ _WS_KEY[i % 4] for i, b in enumerate(payload))


#: OCPP-J 1.6 section 3: the Charge Point's opening handshake, offering
#: ocpp1.6 and ocpp1.5 (the section's example), and the answer selecting one.
_OCPP_REQUEST = (
    b"GET /webServices/ocpp/CP3211 HTTP/1.1\r\nHost: some.server.com:33033\r\n"
    b"Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: x3JJHMbDL1EzLkh9GBhXDw==\r\n"
    b"Sec-WebSocket-Protocol: ocpp1.6, ocpp1.5\r\nSec-WebSocket-Version: 13\r\n\r\n"
)
_OCPP_ANSWER = (
    b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    b"Sec-WebSocket-Accept: HSmrc0sMlYUkAGmm5OPpG2HaGWk=\r\n"
    b"Sec-WebSocket-Protocol: ocpp1.6\r\n\r\n"
)
#: OCPP 1.6 section 6.3 and 6.4: BootNotification.req and .conf.
_BOOT = b'{"chargePointVendor":"VendorX","chargePointModel":"SingleSocketCharger"}'
_BOOT_CONF = b'{"status":"Accepted","currentTime":"2013-02-01T20:53:32.486Z","interval":300}'
_Want = dict[str, int | bytes | None]


def _text(payload: bytes, *, masked: bool) -> bytes:
    """One text frame (RFC 6455 section 5.2), masked for a client (section 5.3)."""
    n = len(payload)
    length = bytes([n]) if n < 126 else bytes([126]) + n.to_bytes(2, "big")
    header = bytes([0x81, length[0] | (0x80 if masked else 0)]) + length[1:]
    return _masked(header, payload) if masked else header + payload


def _call(uid: bytes, action: bytes, payload: bytes = b"{}") -> bytes:
    """A CALL (OCPP-J 1.6 section 4.2.1)."""
    return b'[2,"' + uid + b'","' + action + b'",' + payload + b"]"


def _result(uid: bytes, payload: bytes = b"{}") -> bytes:
    """A CALLRESULT (OCPP-J 1.6 section 4.2.2)."""
    return b'[3,"' + uid + b'",' + payload + b"]"


def _called(uid: bytes, action: bytes, payload: bytes = b"{}") -> _Want:
    """What a segment whose only message is that CALL reports."""
    return {
        "message_type_id": 2,
        "unique_id": uid,
        "action": action,
        "payload": payload,
        "message_count": 1,
    }


def _answered(uid: bytes, action: bytes | None, payload: bytes = b"{}") -> _Want:
    """What a segment whose only message is a CALLRESULT reports: ``action``,
    the CALL's it is linked to (``None``: none)."""
    return {
        "message_type_id": 3,
        "unique_id": uid,
        "action": action,
        "payload": payload,
        "message_count": 1,
    }


def _session_tests(project: Path) -> list[SessionTest]:
    tests = [_load(project, p) for p in sorted((project / "tests").glob("*.yaml"))]
    return [t for t in tests if isinstance(t, SessionTest)]


@pytest.mark.parametrize("project", ["websocket", "ocpp"], indirect=True)
def test_the_session_tests_follow_the_plugins_state(
    project: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    """The WebSocket and OCPP examples' session tests (#99; written from the
    replays of #40 and #41): several frames in a segment, frames and headers
    over segments, retransmissions, lost bytes, refused upgrades, answers
    linked to their CALL, idle gaps and sessions longer than mmt-dpi's TCP
    classifies, permessage-deflate (#107) (examples/README.md), each packet
    checked with every attribute the session lists; then under the
    sanitizers, with their corrupted copies. Without its CALL, a CALLRESULT is not linked: the
    expected action comes from the session, not from the packet."""
    sdk, cc = str(_sdk()), _cc()
    sessions = _session_tests(project)
    assert len(sessions) == {"websocket": 24, "ocpp": 23}[project.name]
    code, doc = _json(
        capsys,
        "test",
        "--sdk",
        sdk,
        "--cc",
        cc,
        "--sanitize",
        "--fuzz-count",
        "300",
        *(f"tests/{Path(t.file).name}" for t in sessions),
    )
    assert code == 0, (doc["error"], doc["result"] and doc["result"]["packets"])
    result = doc["result"]
    frames = {t.id: len(build_frames(t)) for t in sessions}
    assert {p["id"]: p["session"] for p in result["packets"]} == frames
    assert all(p["status"] == "pass" for p in result["packets"])
    copies = sum(n * (1 + math.ceil(300 / n)) for n in frames.values())
    assert result["sanitize"] == {"seed": 0, "count": copies, "crashes": []}

    if project.name != "ocpp":
        return
    path = project / "tests" / "session-after-handshake.yaml"
    text = path.read_text()
    # Drop the CALL, the first step: its CALLRESULT is now the first packet.
    first = text.index("  - from:")
    second = text.index("  - from:", first + 1)
    path.write_text(text[:first] + text[second:])
    code, doc = _json(
        capsys, "test", "--sdk", sdk, "--cc", cc, "tests/session-after-handshake.yaml"
    )
    assert code == 6, doc["error"]
    (packet,) = doc["result"]["packets"]
    assert packet["failures"] == [
        {
            "attribute": "action",
            "expected": "52 65 6d 6f 74 65 53 74 61 72 74 54 72 61 6e 73 61 63 74 69 6f 6e",
            "actual": "absent",
            "packet": 0,
        }
    ]


def _ocpp_project(tmp_path: Path, name: str, capsys: pytest.CaptureFixture[str]) -> Path:
    """A copy of an example, built and tested with its harness; the current
    directory."""
    sdk, cc = _sdk(), _cc()
    _require_profile(name)
    project = _copy(tmp_path, name)
    os.chdir(project)
    code, doc = _json(capsys, "test", "--sdk", str(sdk), "--cc", cc)
    assert code == 0, (doc["error"], doc["result"] and doc["result"]["packets"])
    return project


def _harness_names(project: Path) -> list[str]:
    """The attributes the project's harness reads, in its order."""
    tests = [_load(project, p) for p in (project / "tests").glob("*.yaml")]
    sizes = {
        c.name: c.size or 0
        for c in resolve_profile("1.10.2", {}, None, None).profile.constants
        if c.group == DATA_TYPE_GROUP
    }
    return [n for n, _ in sorted(harness_lengths(tests, sizes).items())]


def _check_replay(
    run: harness.HarnessRun,
    names: list[str],
    frames: list[bytes],
    want: dict[int, _Want | None],
) -> None:
    """Each frame is the plugin's, directly above websocket_example (992),
    both at the TCP payload (#96), with the attributes ``want`` gives it
    (unlisted ones absent), or not (``None``)."""
    assert harness.crash_reason(run, len(frames)) is None, run.stderr
    parsed = harness.parse_check(run.lines, names)
    assert parsed.malformed is None and parsed.error is None, run.lines
    assert sorted(parsed.observations) == list(range(len(frames)))
    for i, observed in parsed.observations.items():
        expected = want.get(i, {})
        if expected is None:
            assert observed.index is None, (i, observed)
            continue
        # Above WebSocket above TCP, both after Ethernet, IPv4 and a 20-byte
        # TCP header.
        assert (observed.index, observed.offset, observed.parent_id) == (5, 54, 992), (
            i,
            observed,
        )
        seen: dict[str, int | bytes | None] = {}
        for name in names:
            value = observed.values[name]
            assert value.kind in ("absent", "int", "hex"), (i, name, value)
            seen[name] = value.data if value.kind == "hex" else value.number
        assert seen == {n: expected.get(n) for n in names}, i


def test_the_ocpp_and_websocket_examples_share_tcp(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], monkeypatch: pytest.MonkeyPatch
) -> None:
    """Both plugins in one plugin directory, each harness loading the other
    plugin first (``harness.run``'s ``extra``, as for plugin.yaml's
    ``plugins``; the WebSocket harness loads OCPP first, so OCPP attaches
    under WebSocket with the deferred call, #96): an ocpp1.6 session is
    WEBSOCKET_EXAMPLE above TCP from its handshake on, and OCPP_EXAMPLE above
    it, both at the TCP payload; a WebSocket session for another subprotocol
    stays WEBSOCKET_EXAMPLE, whatever its frames look like (examples/README.md,
    "OCPP 1.6-J")."""
    sdk = _sdk()
    monkeypatch.delenv("MMT_PLUGIN_SDK_PROFILE", raising=False)
    monkeypatch.chdir(tmp_path)
    websocket = _ocpp_project(tmp_path, "websocket", capsys)
    ocpp = _ocpp_project(tmp_path, "ocpp", capsys)
    ocpp_plugin = ocpp / "build" / "mmtp_ocpp_example.so"
    websocket_plugin = websocket / "build" / "mmtp_websocket_example.so"

    frames: list[bytes] = []
    ocpp_want: dict[int, _Want | None] = {}
    o = Connection(frames, bytes([198, 18, 0, 31]), 49300, 9000)
    o.open()
    for i in range(3):
        ocpp_want[i] = None
    ocpp_want[o.client(_OCPP_REQUEST)] = {}
    ocpp_want[o.server(_OCPP_ANSWER)] = {}
    ocpp_want[o.client(_text(_call(b"1", b"BootNotification", _BOOT), masked=True))] = _called(
        b"1", b"BootNotification", _BOOT
    )
    ocpp_want[o.server(_text(_result(b"1", _BOOT_CONF), masked=False))] = _answered(
        b"1", b"BootNotification", _BOOT_CONF
    )
    ocpp_session = len(frames)
    w = Connection(frames, bytes([198, 18, 0, 32]), 49301, 9000)
    w.open()
    w.client(_WS_REQUEST)
    w.server(_WS_ANSWER)
    w.client(_masked(b"\x81\x85", _HELLO))
    w.server(_text(_call(b"1", b"Heartbeat"), masked=False))  # OCPP-J shaped, in a chat session
    for i in range(ocpp_session, len(frames)):
        ocpp_want[i] = None
    packets = tmp_path / "both.bin"
    harness.write_packets(packets, [harness.Record(f, frame=True) for f in frames])

    def both(project: Path, plugin: Path, other: Path) -> harness.HarnessRun:
        return harness.run(
            project / "build" / "test" / "harness",
            ["check", str(packets)],
            plugin,
            sdk / "plugins",
            timeout=60,
            extra=[other],
        )

    run = both(ocpp, ocpp_plugin, websocket_plugin)
    _check_replay(run, _harness_names(ocpp), frames, ocpp_want)

    run = both(websocket, websocket_plugin, ocpp_plugin)
    assert harness.crash_reason(run, len(frames)) is None, run.stderr
    parsed = harness.parse_check(run.lines, _harness_names(websocket))
    assert parsed.malformed is None and parsed.error is None, run.lines
    assert sorted(parsed.observations) == list(range(len(frames)))
    # WEBSOCKET_EXAMPLE from each session's request on, directly above TCP:
    # in the OCPP session (OCPP above it) and in the chat session.
    chat = ocpp_session + 3
    for i, observed in parsed.observations.items():
        where = (4, 54) if 3 <= i < ocpp_session or i >= chat else (None, None)
        assert (observed.index, observed.offset) == where, (i, observed)
    assert parsed.observations[3].values["handshake"].number == 1
    assert parsed.observations[chat].values["handshake"].number == 1
    assert parsed.observations[chat + 2].values["payload"].data == _HELLO
