"""``mmt-plugin test`` with a fake SDK, the fake compiler of the build tests
(``tests/unit/build/fakes.py``) and, where packets run, a fake harness run
(``mmt_plugin.testing.harness.run`` replaced): the stages, the packet
tests' errors, ``--no-deps``, the restart after a crash, ``--fail-fast``,
``--sanitize``'s crashes, the advisory bench, the result schema and the
output. ``test_sdk.py`` runs the real harness against a real mmt-dpi."""

from __future__ import annotations

import importlib.util
import json
from collections.abc import Callable, Sequence
from pathlib import Path
from types import ModuleType
from typing import Any

import pytest
from jsonschema import Draft202012Validator

from mmt_plugin import schemas
from mmt_plugin.cli import main
from mmt_plugin.codegen import scaffold
from mmt_plugin.commands import test as test_module
from mmt_plugin.commands.generate import make_generation
from mmt_plugin.commands.test import TestCommand, packet_paths
from mmt_plugin.diagnostics import CliError
from mmt_plugin.sdk.resolve import resolve_profile
from mmt_plugin.testing import harness
from mmt_plugin.testing.frames import build_frame, parse_through
from mmt_plugin.testing.fuzz import fuzz_packets, mutate_frames
from mmt_plugin.testing.session import SessionTest, build_frames, load_test
from mmt_plugin.ui.streams import ColorTier, StreamStyle

MODEL = """Protocol {
    Properties { label = "fakeproto" id = "991" encoding = "network" }
    Attributes {
        attribute { alias="kind" data_type="MMT_U8_DATA" data_len="1" offset="0" scope="packet" }
        attribute { alias="size" data_type="MMT_U16_DATA" data_len="2" offset="1" scope="packet" }
    }
}
"""


def _packet(name: str, data: str, kind: int, size: int) -> str:
    return f"""schema: 1
id: "fakeproto/{name}"
bytes:
  - "{data}"
expect:
  protocol: "FAKEPROTO"
  proto_id: 991
  next:
    kind: "none"
  attributes:
    - name: "kind"
      type: "MMT_U8_DATA"
      offset: 0
      length: 1
      value: {kind}
    - name: "size"
      type: "MMT_U16_DATA"
      offset: 1
      length: 2
      value: {size}
"""


#: Three packet tests, in file name order: a, b, c.
PACKETS = {
    "a": ("01 00 02", 1, 2),
    "b": ("02 00 03", 2, 3),
    "c": ("03 00 04", 3, 4),
}

Run = Callable[..., tuple[int, dict[str, Any]]]


def _fakes() -> ModuleType:
    spec = importlib.util.spec_from_file_location(
        "packettest_build_fakes", Path(__file__).parents[1] / "build" / "fakes.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


FAKES = _fakes()


@pytest.fixture
def project(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    """The current directory: ``model.pdl``, its scaffold, three packet tests."""
    work = tmp_path / "project"
    (work / "src").mkdir(parents=True)
    (work / "tests").mkdir()
    (work / "model.pdl").write_text(MODEL)
    choice = resolve_profile("1.10.2", {}, None, None)
    generation, _, _ = make_generation("model.pdl", MODEL.encode(), choice)
    assert generation is not None
    impl = scaffold(generation, choice.profile)
    (work / impl.path).write_text(impl.text)
    for name, (data, kind, size) in PACKETS.items():
        (work / "tests" / f"{name}.yaml").write_text(_packet(name, data, kind, size))
    monkeypatch.chdir(work)
    for name in ("MMT_PLUGIN_SDK_PROFILE", "MMT_BASE", "CC", "FAKE_CC_LINK_FAIL", "FAKE_CC_SLEEP"):
        monkeypatch.delenv(name, raising=False)
    return work


@pytest.fixture
def sdk(tmp_path: Path) -> Path:
    root: Path = FAKES.fake_sdk(tmp_path / "sdk")
    (root / "plugins").mkdir()
    (root / "plugins" / harness.TCPIP).write_text("fake\n")
    return root


@pytest.fixture
def cc(tmp_path: Path) -> Path:
    path: Path = FAKES.fake_cc(tmp_path / "bin")
    return path


@pytest.fixture
def run(tmp_path: Path, sdk: Path, cc: Path, capsys: pytest.CaptureFixture[str]) -> Run:
    """``mmt-plugin --json test --model model.pdl --sdk SDK --cc CC ARGS``:
    the exit code and the envelope, checked against both schemas."""
    envelope = Draft202012Validator(schemas.load_cli_schema(schemas.ENVELOPE))
    result = Draft202012Validator(schemas.result_schema("test"))
    command = TestCommand(pkg_config_dirs=[], default_prefix=str(tmp_path / "no-sdk"))

    def go(*args: str) -> tuple[int, dict[str, Any]]:
        argv = ["--json", "test", "--model", "model.pdl", "--sdk", str(sdk), "--cc", str(cc)]
        code = main([*argv, *args], commands=[command])
        out = capsys.readouterr()
        doc: dict[str, Any] = json.loads(out.out)
        envelope.validate(doc)
        assert doc["exit_code"] == code
        if doc["result"] is not None:
            result.validate(doc["result"])
        return code, doc

    return go


def _stages(doc: dict[str, Any]) -> dict[str, str]:
    return {s["name"]: s["status"] for s in doc["result"]["stages"]}


def _codes(doc: dict[str, Any]) -> list[str]:
    return [d["code"] for d in doc["diagnostics"]]


#: What the fake harness prints per packet of a check run, by its first byte:
#: ``None`` for a crash, else (kind, size).
Script = dict[int, tuple[int, int] | None]


class FakeHarness:
    """Replaces ``harness.run``: answers check, fuzz and bench runs from the
    packet file, and records each run's mode and packet count. A whole frame
    (a run through the parent) is classified when ``frame_match`` (an offset
    in the frame, and the bytes there) holds, as protocol ``frame_parent``'s
    child at ``frame_offset``, where its payload starts."""

    def __init__(self) -> None:
        self.check: Script = {}
        self.fuzz_crash: set[bytes] = set()
        self.bench: list[str] | None = None
        self.error: str | None = None
        self.exit_early: set[int] = set()
        self.setup_crash = False
        self.runs: list[tuple[str, int, str]] = []
        #: Each run's other plugins (``extra``), in load order.
        self.extras: list[list[Path]] = []
        self.frames: list[bytes] = []
        self.frame_match: tuple[int, bytes] | None = None
        self.frame_offset = 42
        self.frame_parent = 376

    def __call__(
        self,
        program: Path,
        args: Sequence[str],
        plugin: Path,
        sdk_plugins: Path,
        *,
        timeout: float,
        on_line: Callable[[str], None] | None = None,
        log: Callable[[str], None] | None = None,
        env: Any = None,
        extra: Sequence[Path] = (),
    ) -> harness.HarnessRun:
        assert program.is_file() and timeout > 0
        self.extras.append(list(extra))
        records = _read(Path(args[1]))
        self.frames = [data for frame, data in records if frame]
        packets = [self._payload(frame, data) for frame, data in records]
        self.runs.append((args[0], len(packets), plugin.parent.name))
        lines: list[str] = []
        if self.error is not None:
            return harness.HarnessRun(3, [f"error {self.error}"])
        lines.append("protocol 991 FAKEPROTO")
        if self.setup_crash:
            return harness.HarnessRun(-6, lines)
        if args[0] == "bench":
            if self.bench is None:
                return harness.HarnessRun(-11, lines)
            return harness.HarnessRun(0, [*lines, *self.bench])
        for n, packet in enumerate(packets):
            if args[0] == "fuzz":
                lines.append(f"at {n}")
                if packet in self.fuzz_crash:
                    return harness.HarnessRun(
                        99, lines, "==1==ERROR: AddressSanitizer: heap-buffer-overflow on x"
                    )
                continue
            lines.append(f"packet {n}")
            if packet is None:
                lines += ["proto none", "next none", "done"]
                continue
            values = self.check.get(packet[0], (packet[0], int.from_bytes(packet[1:3], "big")))
            if values is None:
                return harness.HarnessRun(-11, lines)
            if packet[0] in self.exit_early:
                return harness.HarnessRun(0, lines)  # user code called exit(0)
            frame = records[n][0]
            lines += [
                f"proto 4 {self.frame_offset} {self.frame_parent}" if frame else "proto 2 14 99",
                "next none",
                f"attr 0 MMT_U8_DATA int {values[0]}",
                f"attr 1 MMT_U16_DATA int {values[1]}",
                "done",
            ]
        return harness.HarnessRun(0, [*lines, f"end {len(packets)}"])

    def _payload(self, frame: bool, data: bytes) -> bytes | None:
        """A packet's bytes, a frame's payload, or ``None``: not classified
        (and a TCP segment without payload)."""
        if not frame:
            return data
        if self.frame_match is None:
            return None
        at, match = self.frame_match
        if data[at : at + len(match)] != match:
            return None
        if self.frame_offset == 54:
            # TCP: the segment's payload, without Ethernet padding; none: not classified.
            end = 14 + int.from_bytes(data[16:18], "big")
            return data[54:end] or None
        return data[self.frame_offset :]


def _read(path: Path) -> list[tuple[bool, bytes]]:
    """The records of a packet file: (whole frame, bytes)."""
    data = path.read_bytes()
    out = []
    while data:
        assert data[0] in (harness.RECORD_PACKET, harness.RECORD_FRAME)
        n = int.from_bytes(data[1:5], "little")
        out.append((data[0] == harness.RECORD_FRAME, data[5 : 5 + n]))
        data = data[5 + n :]
    return out


@pytest.fixture
def fake(monkeypatch: pytest.MonkeyPatch) -> FakeHarness:
    found = FakeHarness()
    monkeypatch.setattr(harness, "run", found)
    return found


# --- stages ------------------------------------------------------------------------


def test_the_packets_pass(project: Path, run: Run, fake: FakeHarness) -> None:
    code, doc = run()
    assert code == 0, doc["error"]
    result = doc["result"]
    assert _stages(doc) == {
        "build": "ran",
        "harness": "ran",
        "packets": "ran",
        "sanitize": "skipped",
        "bench": "skipped",
    }
    assert result["summary"] == {"total": 3, "passed": 3, "failed": 0, "skipped": 0}
    assert [(p["id"], p["file"], p["status"], p["attributes"]) for p in result["packets"]] == [
        (f"fakeproto/{n}", f"tests/{n}.yaml", "pass", 2) for n in "abc"
    ]
    assert result["sanitize"] is None and result["bench"] is None
    assert (project / "build" / "test" / "harness.c").is_file()
    assert fake.runs == [("check", 3, "build")]
    # A second run: the plugin and the harness are up to date.
    code, doc = run()
    assert code == 0
    assert _stages(doc)["build"] == "up-to-date" and _stages(doc)["harness"] == "up-to-date"


def test_a_failing_packet_reports_the_attribute_and_both_values(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.check[2] = (2, 1792)
    code, doc = run()
    assert code == 6
    assert doc["error"]["code"] == "test.packet-failed"
    assert doc["error"]["message"] == "1 of 3 packets failed"
    b = doc["result"]["packets"][1]
    assert b["status"] == "fail"
    assert b["failures"] == [{"attribute": "size", "expected": "3", "actual": "1792"}]
    assert _stages(doc)["packets"] == "failed"
    failed = [d for d in doc["diagnostics"] if d["code"] == "test.packet-failed"]
    assert [d["location"]["file"] for d in failed] == ["tests/b.yaml"]
    assert failed[0]["message"] == "fakeproto/b: size: expected 3, got 1792"


def test_the_harness_restarts_after_a_crash_so_every_packet_runs(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.check[1] = None  # the first packet crashes the harness
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.crash"
    statuses = [p["status"] for p in doc["result"]["packets"]]
    assert statuses == ["crash", "pass", "pass"]
    assert doc["result"]["packets"][0]["failures"] == [
        {"attribute": "<harness>", "expected": "no crash", "actual": "killed by SIGSEGV"}
    ]
    assert [r[:2] for r in fake.runs] == [("check", 3), ("check", 2)]
    assert doc["result"]["summary"]["failed"] == 1


def test_two_crashes_in_the_middle_each_restart_the_harness(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    (project / "tests" / "d.yaml").write_text(_packet("d", "04 00 05", 4, 5))
    fake.check[2] = None
    fake.check[4] = None
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.crash"
    assert [p["status"] for p in doc["result"]["packets"]] == ["pass", "crash", "pass", "crash"]
    assert [r[:2] for r in fake.runs] == [("check", 4), ("check", 2)]


def test_a_harness_that_exits_before_the_end_is_a_crash(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.exit_early = {2}
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.crash"
    statuses = [p["status"] for p in doc["result"]["packets"]]
    assert statuses == ["pass", "crash", "pass"]
    reason = doc["result"]["packets"][1]["failures"][0]["actual"]
    assert reason == "the harness exited before the end (exit status 0)"
    fake.exit_early = set()
    fake.fuzz_crash = set()
    code, doc = run("--sanitize", "--fuzz-count", "3")
    assert code == 0, doc["error"]


def test_a_crash_before_the_first_packet_is_a_load_failure(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.setup_crash = True
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.load-failed"
    assert [p["status"] for p in doc["result"]["packets"]] == ["skipped"] * 3
    assert len(fake.runs) == 1


def test_fail_fast_on_a_value_mismatch(project: Path, run: Run, fake: FakeHarness) -> None:
    fake.check[2] = (2, 9)
    code, doc = run("--fail-fast")
    assert code == 6 and doc["error"]["code"] == "test.packet-failed"
    assert [p["status"] for p in doc["result"]["packets"]] == ["pass", "fail", "skipped"]


def test_two_packet_tests_with_one_id_are_a_bad_packet_test(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    (project / "tests" / "d.yaml").write_text(_packet("a", "04 00 05", 4, 5))
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    assert [d["location"]["file"] for d in doc["diagnostics"]] == ["tests/d.yaml"]


def test_fail_fast_stops_at_the_first_failing_packet(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.check[1] = None
    code, doc = run("--fail-fast")
    assert code == 6
    assert [p["status"] for p in doc["result"]["packets"]] == ["crash", "skipped", "skipped"]
    assert doc["result"]["summary"] == {"total": 3, "passed": 0, "failed": 1, "skipped": 2}
    assert len(fake.runs) == 1


def test_a_plugin_that_does_not_load_is_exit_6(project: Path, run: Run, fake: FakeHarness) -> None:
    fake.error = "init_extraction() failed: a plugin did not load"
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.load-failed"
    assert "init_extraction() failed" in doc["error"]["message"]


def test_no_packet_test_is_a_warning_and_strict_fails_on_it(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    for p in (project / "tests").iterdir():
        p.unlink()
    code, doc = run()
    assert code == 0, doc["error"]
    assert _codes(doc) == ["test.no-packets"]
    assert _stages(doc)["build"] == "ran" and _stages(doc)["harness"] == "skipped"
    assert doc["result"]["summary"]["total"] == 0 and fake.runs == []
    code, doc = run("--strict")
    assert code == 6 and doc["error"]["code"] == "test.no-packets"


def test_a_bad_packet_test_is_exit_3_before_anything_is_built(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    (project / "tests" / "b.yaml").write_text("schema: 1\nid: x\n")
    (project / "tests" / "c.yaml").write_text("schema: 2\n")
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    assert doc["error"]["message"] == "2 packet tests cannot be read"
    files = [d["location"]["file"] for d in doc["diagnostics"]]
    assert files == ["tests/b.yaml", "tests/c.yaml"]
    assert set(_stages(doc).values()) == {"skipped"}
    assert not (project / "build").exists()


def test_no_deps_is_exit_7_while_the_plugin_is_stale(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    code, doc = run("--no-deps")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert _stages(doc)["build"] == "stale"
    assert not (project / "build" / "mmtp_fakeproto.so").exists()
    assert fake.runs == []
    assert run()[0] == 0
    code, doc = run("--no-deps")
    assert code == 0 and _stages(doc)["build"] == "up-to-date"


def test_a_compile_error_is_exit_5(project: Path, run: Run, fake: FakeHarness) -> None:
    impl = project / "src" / "fakeproto_impl.c"
    impl.write_text("#error broken\n" + impl.read_text())
    code, doc = run()
    assert code == 5 and doc["error"]["code"] == "build.compile-failed"
    assert _stages(doc)["build"] == "failed" and _stages(doc)["packets"] == "skipped"
    assert [p["status"] for p in doc["result"]["packets"]] == ["skipped"] * 3


def test_an_sdk_without_libmmt_tcpip_is_exit_4(
    project: Path, run: Run, sdk: Path, fake: FakeHarness
) -> None:
    (sdk / "plugins" / harness.TCPIP).unlink()
    code, doc = run()
    assert code == 4 and doc["error"]["code"] == "sdk.invalid-prefix"


@pytest.mark.parametrize(
    "args",
    [
        ("--seed", "-1"),
        ("--seed", "x"),
        ("--fuzz-count", "0"),
        ("no-such-*.yaml",),
        ("--model", "-"),
    ],
)
def test_bad_arguments_are_usage_errors(
    project: Path, run: Run, fake: FakeHarness, args: tuple[str, ...]
) -> None:
    code, doc = run(*args)
    assert code == 2, doc["error"]


def test_packets_are_files_directories_or_globs(project: Path, tmp_path: Path) -> None:
    tests = project / "tests"
    assert packet_paths([], project) == [tests / f"{n}.yaml" for n in "abc"]
    assert packet_paths(["tests/b.yaml", "tests/*.yaml"], project) == [
        tests / f"{n}.yaml" for n in "bac"
    ]
    assert packet_paths([str(tests)], project) == [tests / f"{n}.yaml" for n in "abc"]
    assert packet_paths([], tmp_path / "empty") == []
    with pytest.raises(CliError) as exc:
        packet_paths(["tests/*.yml"], project)
    assert exc.value.code == "usage.invalid-value"


# --- --sanitize and --bench ------------------------------------------------------------


def test_sanitize_builds_a_sanitized_plugin_and_reports_crashes_by_seed(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 0, doc["error"]
    assert doc["result"]["sanitize"] == {"seed": 5, "count": 63, "crashes": []}
    assert _stages(doc)["sanitize"] == "ran"
    assert (project / "build" / "sanitize" / "mmtp_fakeproto.so").is_file()
    assert ("fuzz", 63, "sanitize") in fake.runs
    flags = json.loads((project / "build" / "test" / ".harness-sanitize.json").read_text())
    assert flags["inputs"]
    # Two of b's random packets crash the sanitized plugin: both are reported,
    # with their index for that seed, and the same seed finds the same ones.
    crashing = fuzz_packets(5, "fakeproto/b", bytes.fromhex("020003"), 20)
    fake.fuzz_crash = {crashing[5], crashing[11]}
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 6 and doc["error"]["code"] == "test.crash"
    crashes = doc["result"]["sanitize"]["crashes"]
    assert [(c["test"], c["index"]) for c in crashes] == [("fakeproto/b", 6), ("fakeproto/b", 12)]
    assert crashes[0]["reason"] == "AddressSanitizer: heap-buffer-overflow"
    assert crashes[0]["bytes"] == crashing[5].hex(" ")
    assert doc["result"]["sanitize"]["count"] == 63
    assert _stages(doc)["sanitize"] == "failed"
    assert (
        run("--sanitize", "--fuzz-count", "20", "--seed", "5")[1]["result"]["sanitize"]
        == (doc["result"]["sanitize"])
    )


# --- through: the plugin's real parent --------------------------------------------------

#: b's selector, and what the fake's UDP classifies: destination port 4433.
THROUGH = "udp:dport=4433"
DPORT_4433 = (36, (4433).to_bytes(2, "big"))


def _through(project: Path, name: str = "b", through: str = THROUGH) -> None:
    path = project / "tests" / f"{name}.yaml"
    path.write_text(path.read_text().replace("bytes:", f'through: "{through}"\nbytes:', 1))


def test_a_test_with_through_also_runs_through_its_parent(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _through(project)
    fake.frame_match = DPORT_4433
    code, doc = run()
    assert code == 0, doc["error"]
    packets = doc["result"]["packets"]
    assert [(p["id"], p.get("through"), p["status"], p["attributes"]) for p in packets] == [
        ("fakeproto/a", None, "pass", 2),
        ("fakeproto/b", None, "pass", 2),
        ("fakeproto/b", THROUGH, "pass", 2),
        ("fakeproto/c", None, "pass", 2),
    ]
    assert packets[2]["file"] == "tests/b.yaml"
    assert doc["result"]["summary"]["total"] == 4
    # The run through the parent is a whole frame: Ethernet, IPv4, UDP.
    records = _read(project / "build" / "test" / "packets.bin")
    assert [frame for frame, _ in records] == [False, False, True, False]
    assert records[1][1] == bytes.fromhex("020003")
    assert records[2][1] == build_frame(parse_through(THROUGH), bytes.fromhex("020003"), 2)
    assert fake.frames == [records[2][1]]


def test_a_parent_that_does_not_classify_fails_only_the_run_through_it(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _through(project)
    fake.frame_match = (36, (4434).to_bytes(2, "big"))  # the plugin's parent is wrong
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.packet-failed"
    assert doc["error"]["message"] == "1 of 4 packets failed"
    statuses = [(p.get("through"), p["status"]) for p in doc["result"]["packets"]]
    assert statuses == [(None, "pass"), (None, "pass"), (THROUGH, "fail"), (None, "pass")]
    assert doc["result"]["packets"][2]["failures"] == [
        {"attribute": "<protocol>", "expected": "FAKEPROTO (991)", "actual": "not classified"}
    ]
    failed = [d for d in doc["diagnostics"] if d["code"] == "test.packet-failed"]
    assert [d["location"]["file"] for d in failed] == ["tests/b.yaml"]
    assert failed[0]["message"] == (
        f"fakeproto/b through {THROUGH}: <protocol>: expected FAKEPROTO (991), got not classified"
    )


def test_a_plugin_under_another_parent_or_offset_fails_on_parent(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _through(project)
    fake.frame_match = DPORT_4433
    fake.frame_parent = 354
    code, doc = run()
    assert code == 6
    assert doc["result"]["packets"][2]["failures"] == [
        {"attribute": "<parent>", "expected": "udp at offset 42", "actual": "tcp at offset 42"}
    ]
    fake.frame_parent, fake.frame_offset = 376, 34
    code, doc = run()
    failures = doc["result"]["packets"][2]["failures"]
    assert failures[0] == {
        "attribute": "<parent>",
        "expected": "udp at offset 42",
        "actual": "udp at offset 34",
    }


def test_a_bad_through_is_exit_3_before_anything_is_built(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _through(project, through="udp:dport=99999")
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    bad = [d for d in doc["diagnostics"] if d["code"] == "model.bad-packet-test"]
    assert bad[0]["location"]["file"] == "tests/b.yaml"
    assert "through: 'udp:dport=99999': dport=99999 is not a number" in bad[0]["message"]
    assert fake.runs == []


def test_sanitize_runs_a_through_test_again_behind_its_lower_layers(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _through(project)
    fake.frame_match = DPORT_4433
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 0, doc["error"]
    assert doc["result"]["sanitize"]["count"] == 84  # 3 * 21, and b's 21 again
    fuzz = _read(project / "build" / "test" / "fuzz.bin")
    assert [frame for frame, _ in fuzz] == [False] * 42 + [True] * 21 + [False] * 21
    data = bytes.fromhex("020003")
    crashing = fuzz_packets(5, "fakeproto/b", data, 20)
    assert fuzz[42][1] == build_frame(parse_through(THROUGH), data, 42)
    assert fuzz[48][1] == build_frame(parse_through(THROUGH), crashing[5], 48)
    # b's sixth random packet crashes the plugin where the harness attaches
    # it and through its parent: two crashes, the second through it.
    fake.fuzz_crash = {crashing[5]}
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 6 and doc["error"]["code"] == "test.crash"
    crashes = doc["result"]["sanitize"]["crashes"]
    assert [(c["test"], c["index"], c.get("through")) for c in crashes] == [
        ("fakeproto/b", 6, None),
        ("fakeproto/b", 6, THROUGH),
    ]
    assert crashes[1]["bytes"] == crashing[5].hex(" ")
    assert crashes[1]["length"] == len(crashing[5])
    messages = [d["message"] for d in doc["diagnostics"] if d["code"] == "test.crash"]
    assert messages[1].startswith(f"fakeproto/b: random packet 6 through {THROUGH} (")


def test_bench_reports_packets_per_second_against_the_empty_plugin(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    samples = [f"sample 1000 {ns}" for ns in (1000000, 2000000, 1000000, 4000000)]
    fake.bench = samples * 2 + samples[:2]
    code, doc = run("--bench")
    assert code == 0, doc["error"]
    bench = doc["result"]["bench"]
    assert bench["pps"] == 750000 and bench["baseline_pps"] == 750000
    assert bench["ratio"] == 1.0
    assert bench["samples"][:4] == [1000000, 500000, 1000000, 250000]
    assert (project / "build" / "test" / "baseline" / "mmtp_fakeproto.so").is_file()
    assert [r[0] for r in fake.runs] == ["check", "bench", "bench"]
    assert fake.runs[2][2] == "baseline"


def test_a_bench_that_fails_never_changes_the_exit_code(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    code, doc = run("--bench", "--strict")
    assert code == 0, doc["error"]
    assert doc["result"]["bench"] is None
    assert _stages(doc)["bench"] == "failed"
    assert "test.bench-failed" in _codes(doc)
    fake.bench = ["sample 1000 x"] * 10  # unparsable output
    code, doc = run("--bench")
    assert code == 0, doc["error"]
    assert _stages(doc)["bench"] == "failed"


# --- session tests (#99) ----------------------------------------------------------------

#: A session test: the client's segments to port 4433 are FAKEPROTO, the
#: server's are not (the fake classifies frames to that port).
SESSION = """schema: 1
id: "fakeproto/session"
session:
  through: "tcp:dport=4433"
  protocol: "FAKEPROTO"
  proto_id: 991
  attributes:
    - name: "kind"
      type: "MMT_U8_DATA"
packets:
  - open: true
  - from: "client"
    bytes:
      - "04 00 05"
    expect:
      attributes:
        - name: "kind"
          value: 4
        - name: "size"
          type: "MMT_U16_DATA"
          value: 5
  - from: "server"
    bytes:
      - "09"
    expect: "none"
  - from: "client"
    bytes:
      - "05 00 06"
    expect:
      attributes:
        - name: "kind"
          value: 5
"""


def _session(project: Path, text: str = SESSION) -> None:
    (project / "tests" / "s.yaml").write_text(text)


def test_a_session_test_runs_its_packets_in_one_harness(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _session(project)
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 354
    code, doc = run()
    assert code == 0, doc["error"]
    packets = doc["result"]["packets"]
    assert [(p["id"], p["status"], p["attributes"], p.get("session")) for p in packets] == [
        ("fakeproto/a", "pass", 2, None),
        ("fakeproto/b", "pass", 2, None),
        ("fakeproto/c", "pass", 2, None),
        ("fakeproto/session", "pass", 3, 6),
    ]
    assert doc["result"]["summary"]["total"] == 4
    # The packet tests in one run, the session in a run of its own, in order.
    assert fake.runs == [("check", 3, "build"), ("check", 6, "build")]
    records = _read(project / "build" / "test" / "session.bin")
    test = load_test(project / "tests" / "s.yaml", "s.yaml", {"MMT_U8_DATA", "MMT_U16_DATA"})
    assert isinstance(test, SessionTest)
    assert records == [(True, f.frame) for f in build_frames(test)]


#: The fake's classification of a TCP segment to port 4433 (its destination port).
DPORT_4433_TCP = (36, (4433).to_bytes(2, "big"))


def test_an_oversized_segment_is_exit_3_before_anything_is_built(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    # 65496 bytes do not fit one IPv4/TCP frame: a bad packet test, never
    # internal.unexpected from the frame builder (#124).
    _session(project, SESSION.replace('"09"', '"' + " ".join(["00"] * 65496) + '"'))
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    bad = [d for d in doc["diagnostics"] if d["code"] == "model.bad-packet-test"]
    assert bad[0]["location"]["file"] == "tests/s.yaml"
    assert "packets[2]: the segment has 65496 bytes" in bad[0]["message"]
    assert not [d for d in doc["diagnostics"] if d["code"] == "internal.unexpected"]
    assert fake.runs == []


def test_a_misspelt_session_key_is_exit_3(project: Path, run: Run, fake: FakeHarness) -> None:
    _session(project, SESSION.replace("\n  attributes:\n", "\n  atributes:\n", 1))
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    bad = [d for d in doc["diagnostics"] if d["code"] == "model.bad-packet-test"]
    assert bad[0]["location"]["file"] == "tests/s.yaml"
    assert "session: unknown key 'atributes'" in bad[0]["message"]
    assert fake.runs == []


def test_a_session_failure_names_its_packet(project: Path, run: Run, fake: FakeHarness) -> None:
    # The last client segment's size is not absent where the session lists only kind,
    # but kind is 7 there; the server's segment is the plugin's where it must not be.
    _session(project, SESSION.replace('"05 00 06"', '"07 00 06"'))
    fake.frame_match = (34 + 0, b"")  # every frame: the server's too
    fake.frame_offset, fake.frame_parent = 54, 354
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.packet-failed"
    (session,) = [p for p in doc["result"]["packets"] if "session" in p]
    assert session["status"] == "fail"
    assert session["failures"] == [
        {
            "attribute": "<protocol>",
            "expected": "not classified",
            "actual": "FAKEPROTO (991)",
            "packet": 2,
        },
        {"attribute": "kind", "expected": "5", "actual": "7", "packet": 3},
    ]
    failed = [d for d in doc["diagnostics"] if d["code"] == "test.packet-failed"]
    assert [d["location"]["file"] for d in failed] == ["tests/s.yaml"]
    assert failed[0]["message"] == (
        "fakeproto/session: packets[2] <protocol>: expected not classified,"
        " got FAKEPROTO (991) (+1 more)"
    )


def test_a_crash_in_a_session_names_its_packet_and_the_rest_still_run(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _session(project)
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 354
    fake.check[5] = None  # the second client segment crashes the harness
    code, doc = run()
    assert code == 6 and doc["error"]["code"] == "test.crash"
    session = doc["result"]["packets"][3]
    assert session["status"] == "crash"
    assert session["failures"][0] == {
        "attribute": "<harness>",
        "expected": "no crash",
        "actual": "killed by SIGSEGV",
        "packet": 3,
    }
    assert [p["status"] for p in doc["result"]["packets"][:3]] == ["pass"] * 3


def test_fail_fast_skips_the_session_tests_after_a_failure(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _session(project)
    fake.check[2] = (2, 9)
    code, doc = run("--fail-fast")
    assert code == 6
    assert [p["status"] for p in doc["result"]["packets"]] == [
        "pass",
        "fail",
        "skipped",
        "skipped",
    ]
    assert fake.runs == [("check", 3, "build")]


def test_fail_fast_runs_a_session_test_before_the_first_failure(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    # "0.yaml" sorts before the packet tests: it runs, and passes, although c fails.
    (project / "tests" / "0.yaml").write_text(SESSION.replace("fakeproto/session", "fakeproto/0"))
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 354
    fake.check[3] = (3, 9)
    code, doc = run("--fail-fast")
    assert code == 6
    statuses = [(p["id"], p["status"]) for p in doc["result"]["packets"]]
    assert statuses == [
        ("fakeproto/0", "pass"),
        ("fakeproto/a", "pass"),
        ("fakeproto/b", "pass"),
        ("fakeproto/c", "fail"),
    ]
    assert fake.runs == [("check", 3, "build"), ("check", 6, "build")]


def test_sanitize_runs_a_session_then_corrupted_copies(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    for name in PACKETS:
        (project / "tests" / f"{name}.yaml").unlink()
    _session(project)
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 354
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 0, doc["error"]
    # 6 packets, then ceil(20 / 6) = 4 copies of them, each in a harness of its own.
    assert doc["result"]["sanitize"] == {"seed": 5, "count": 30, "crashes": []}
    assert [r for r in fake.runs if r[0] == "fuzz"] == [("fuzz", 6, "sanitize")] * 5
    test = load_test(project / "tests" / "s.yaml", "s.yaml", {"MMT_U8_DATA", "MMT_U16_DATA"})
    assert isinstance(test, SessionTest)
    frames = [f.frame for f in build_frames(test)]
    copy = mutate_frames(5, "fakeproto/session", 4, frames, 54)
    assert _read(project / "build" / "test" / "fuzz-session.bin") == [(True, f) for f in copy]
    # The session's own second client segment crashes: copy 0, packets[3].
    fake.fuzz_crash = {bytes.fromhex("050006")}
    code, doc = run("--sanitize", "--fuzz-count", "20", "--seed", "5")
    assert code == 6 and doc["error"]["code"] == "test.crash"
    crash = doc["result"]["sanitize"]["crashes"][0]
    assert crash == {
        "test": "fakeproto/session",
        "index": 0,
        "packet": 3,
        "length": 3,
        "reason": "AddressSanitizer: heap-buffer-overflow",
        "bytes": "05 00 06",
    }
    messages = [d["message"] for d in doc["diagnostics"] if d["code"] == "test.crash"]
    assert messages[0].startswith("fakeproto/session: the session, packets[3] (3 bytes, --seed 5)")


def test_bench_skips_session_tests(project: Path, run: Run, fake: FakeHarness) -> None:
    for name in PACKETS:
        (project / "tests" / f"{name}.yaml").unlink()
    _session(project)
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 354
    code, doc = run("--bench")
    assert code == 0, doc["error"]
    assert _stages(doc)["bench"] == "failed" and doc["result"]["bench"] is None
    assert "test.bench-failed" in _codes(doc)
    assert [r[0] for r in fake.runs] == ["check"]


# --- plugins: the other plugins to load (#145) ------------------------------------------


def _yaml_model(label: str, pid: int, plugins: Sequence[str] = ()) -> str:
    named = "".join(f"  - {json.dumps(p)}\n" for p in plugins)
    return (
        f"schema: 1\nprotocol:\n  label: {label}\n  id: {pid}\n  encoding: network\n"
        + (f"plugins:\n{named}" if plugins else "")
        + "attributes:\n"
        "  - name: kind\n    type: MMT_U8_DATA\n    offset: 0\n"
        "  - name: size\n    type: MMT_U16_DATA\n    offset: 1\n"
    )


def _yaml_project(directory: Path, label: str, pid: int, plugins: Sequence[str] = ()) -> Path:
    """A plugin.yaml project, with its scaffold, in ``directory``."""
    (directory / "src").mkdir(parents=True, exist_ok=True)
    text = _yaml_model(label, pid, plugins)
    (directory / "plugin.yaml").write_text(text)
    choice = resolve_profile("1.10.2", {}, None, None)
    generation, _, _ = make_generation("plugin.yaml", text.encode(), choice, "yaml")
    assert generation is not None
    impl = scaffold(generation, choice.profile)
    (directory / impl.path).write_text(impl.text)
    return directory


def _named(project: Path, *plugins: str) -> None:
    """The project's own model as plugin.yaml, naming ``plugins``."""
    (project / "plugin.yaml").write_text(_yaml_model("fakeproto", 991, plugins))


def test_named_plugins_are_built_and_loaded_before_the_plugin_parents_first(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    # The child's file name (mmtp_fakeproto.so) sorts before its parents':
    # only the order of plugins: decides the load order.
    _yaml_project(tmp_path / "grand", "zgrand", 993)
    _yaml_project(tmp_path / "parent", "zparent", 992, ["../grand"])
    built = tmp_path / "lib" / "mmtp_zother.so"
    built.parent.mkdir()
    built.write_text("fake\n")
    _named(project, "../parent", "../lib/mmtp_zother.so")
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, doc["error"]
    grand = tmp_path / "grand" / "build" / "mmtp_zgrand.so"
    parent = tmp_path / "parent" / "build" / "mmtp_zparent.so"
    assert grand.is_file() and parent.is_file()
    assert doc["result"]["plugins"] == [
        {"path": str(grand), "project": str(tmp_path / "grand"), "build": "ran"},
        {"path": str(parent), "project": str(tmp_path / "parent"), "build": "ran"},
        {"path": str(built), "project": None, "build": None},
    ]
    assert fake.runs == [("check", 3, "build")]
    assert fake.extras == [[grand, parent, built]]
    assert _stages(doc)["build"] == "ran"
    # Up to date: nothing is built again, and --no-deps passes.
    code, doc = run("--model", "plugin.yaml", "--no-deps")
    assert code == 0, doc["error"]
    assert _stages(doc)["build"] == "up-to-date"
    assert [p["build"] for p in doc["result"]["plugins"]] == ["up-to-date", "up-to-date", None]


def test_every_harness_run_loads_the_named_plugins(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    _yaml_project(tmp_path / "parent", "zparent", 992)
    _named(project, "../parent")
    fake.bench = [f"sample 1000 {n}" for n in range(1, 11)]
    code, doc = run("--model", "plugin.yaml", "--sanitize", "--fuzz-count", "2", "--bench")
    assert code == 0, doc["error"]
    parent = tmp_path / "parent" / "build" / "mmtp_zparent.so"
    assert [r[0] for r in fake.runs] == ["check", "fuzz", "bench", "bench"]
    assert fake.extras == [[parent]] * 4
    # The named plugin is not built again with the sanitizers.
    assert not (tmp_path / "parent" / "build" / "sanitize").exists()


def test_no_deps_is_exit_7_while_a_named_project_is_stale(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    _yaml_project(tmp_path / "parent", "zparent", 992)
    _named(project, "../parent")
    assert run("--model", "plugin.yaml", "--no-deps")[0] == 7  # the plugin itself is stale
    assert run("--model", "plugin.yaml")[0] == 0
    (tmp_path / "parent" / "build" / "mmtp_zparent.so").unlink()
    code, doc = run("--model", "plugin.yaml", "--no-deps")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert str(tmp_path / "parent") in doc["error"]["message"]
    assert _stages(doc)["build"] == "stale"
    assert doc["result"]["plugins"][0]["build"] == "stale"
    assert not (tmp_path / "parent" / "build" / "mmtp_zparent.so").exists()
    # Stale generated files too: the project's own generate --check says so.
    (tmp_path / "parent" / "plugin.yaml").write_text(_yaml_model("zparent", 997))
    code, doc = run("--model", "plugin.yaml", "--no-deps")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert doc["result"]["plugins"][0]["build"] == "stale"


def test_a_named_project_that_does_not_build_is_its_build_error(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    parent = _yaml_project(tmp_path / "parent", "zparent", 992)
    impl = parent / "src" / "zparent_impl.c"
    impl.write_text("#error broken\n" + impl.read_text())
    _named(project, "../parent")
    code, doc = run("--model", "plugin.yaml")
    assert code == 5 and doc["error"]["code"] == "build.compile-failed"
    assert doc["error"]["message"].startswith(f"the plugin of {parent}: ")
    # Its diagnostics point at its files, as this project writes them.
    located = [d["location"]["file"] for d in doc["diagnostics"] if d["code"] == "build.cc"]
    assert located == [str(impl)]
    assert _stages(doc)["build"] == "failed" and fake.runs == []


@pytest.mark.parametrize(
    ("plugins", "message"),
    [
        (["../missing"], "plugins: ../missing not found"),
        (["../empty"], "is a directory without a plugin.yaml"),
        (["../notes.txt"], "is neither a project directory nor a .so file"),
        (["../parent", "../parent/"], "plugins: ../parent/ is named twice"),
        (["."], "is a project that loads this one: a cycle"),
        (["../loop"], "is a project that loads this one: a cycle"),
        (["../same"], "is a project with this plugin's label, fakeproto"),
        (["../parent", "../twin"], "has the label zparent of another named project"),
        (["../broken"], "plugins: cannot read"),
        (["build/mmtp_fakeproto.so"], "is the plugin's own file name"),
    ],
)
def test_a_bad_plugins_entry_is_exit_3_at_the_entry(
    project: Path,
    tmp_path: Path,
    run: Run,
    fake: FakeHarness,
    plugins: list[str],
    message: str,
) -> None:
    (tmp_path / "empty").mkdir()
    (tmp_path / "notes.txt").write_text("not a plugin\n")
    _yaml_project(tmp_path / "parent", "zparent", 992)
    _yaml_project(tmp_path / "twin", "zparent", 994)
    _yaml_project(tmp_path / "loop", "zloop", 995, ["../project"])
    _yaml_project(tmp_path / "same", "fakeproto", 996)
    (tmp_path / "broken").mkdir()
    (tmp_path / "broken" / "plugin.yaml").write_text("schema: 1\n")
    (project / "build").mkdir(exist_ok=True)
    (project / "build" / "mmtp_fakeproto.so").write_text("")
    _named(project, *plugins)
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.bad-plugin", doc["error"]
    assert message in doc["error"]["message"]
    errors = [d for d in doc["diagnostics"] if d["code"] == "model.bad-plugin"]
    assert len(errors) == 1
    location = errors[0]["location"]
    if plugins == ["../loop"]:
        # The entry that closes the cycle, in the project that names this one.
        assert (location["file"], location["line"]) == (str(tmp_path / "loop" / "plugin.yaml"), 7)
    else:
        # The last entry's line: plugins: is line 6.
        assert (location["file"], location["line"]) == ("plugin.yaml", 6 + len(plugins))
    assert _stages(doc)["build"] == "failed" and fake.runs == []


def test_an_absolute_plugins_entry_is_a_schema_error(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    _named(project, str(tmp_path / "parent"))
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.schema"


def test_a_model_without_plugins_loads_only_the_plugin(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    _named(project)
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, doc["error"]
    assert doc["result"]["plugins"] == [] and fake.extras == [[]]


#: The parent's packet test: its 4-byte header, through Ethernet (EtherType 0x88b6).
_PARENT_TEST = """schema: 1
id: "zparent/basic"
through: "ethernet:ethertype=0x88b6"
bytes:
  - "aa bb cc dd"
expect:
  protocol: "ZPARENT"
  proto_id: 992
  next:
    kind: "none"
  attributes: []
"""


def _plugin_parent(project: Path, tmp_path: Path, through: str = "zparent") -> Path:
    """A parent project (zparent, 992) with one packet test through Ethernet,
    named in the project's plugins, and b's test through ``through``."""
    parent = _yaml_project(tmp_path / "parent", "zparent", 992)
    (parent / "tests").mkdir()
    (parent / "tests" / "basic.yaml").write_text(_PARENT_TEST)
    _named(project, "../parent")
    _through(project, through=through)
    return parent


def test_through_names_a_plugin_parent_and_runs_behind_its_packet_test(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    _plugin_parent(project, tmp_path)
    fake.frame_match = (12, bytes.fromhex("88b6aabbccdd"))
    fake.frame_offset, fake.frame_parent = 18, 992
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, doc["error"]
    packets = doc["result"]["packets"]
    assert [(p.get("through"), p["status"]) for p in packets] == [
        (None, "pass"),
        (None, "pass"),
        ("zparent", "pass"),
        (None, "pass"),
    ]
    # The frame is the parent's test, Ethernet then its header, then b's bytes.
    lower = parse_through("ethernet:ethertype=0x88b6")
    assert fake.frames == [build_frame(lower, bytes.fromhex("aabbccdd020003"), 2)]
    # Under another parent, or at another offset: <parent>, by the parent's label.
    fake.frame_parent = 376
    code, doc = run("--model", "plugin.yaml")
    assert code == 6
    assert doc["result"]["packets"][2]["failures"] == [
        {"attribute": "<parent>", "expected": "zparent at offset 18", "actual": "udp at offset 18"}
    ]
    fake.frame_parent, fake.frame_offset = 992, 14
    code, doc = run("--model", "plugin.yaml")
    assert doc["result"]["packets"][2]["failures"][0] == {
        "attribute": "<parent>",
        "expected": "zparent at offset 18",
        "actual": "zparent at offset 14",
    }


def test_test_picks_the_plugin_parents_packet_test_and_its_header(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    parent = _plugin_parent(project, tmp_path, "zparent:test=zparent/udp")
    # A test before it without through, and one whose next protocol starts
    # after 2 bytes: only those 2 are the parent's header.
    (parent / "tests" / "a.yaml").write_text(
        _PARENT_TEST.replace('through: "ethernet:ethertype=0x88b6"\n', "")
    )
    (parent / "tests" / "udp.yaml").write_text(
        _PARENT_TEST.replace("zparent/basic", "zparent/udp")
        .replace("ethernet:ethertype=0x88b6", "udp:dport=4433")
        .replace('kind: "none"', 'kind: "proto"\n    proto_id: 991\n    offset: 2')
    )
    fake.frame_match = DPORT_4433
    fake.frame_offset, fake.frame_parent = 44, 992
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, doc["error"]
    lower = parse_through("udp:dport=4433")
    assert fake.frames == [build_frame(lower, bytes.fromhex("aabb020003"), 2)]
    # With --sanitize, its random packets run behind the same layers.
    code, doc = run("--model", "plugin.yaml", "--sanitize", "--fuzz-count", "2", "--seed", "1")
    assert code == 0, doc["error"]
    fuzz = _read(project / "build" / "test" / "fuzz.bin")
    frames = [data for frame, data in fuzz if frame]
    assert len(frames) == 3
    assert all(f.startswith(build_frame(lower, b"\xaa\xbb", 0)[:12]) for f in frames)
    assert frames[0] == build_frame(lower, bytes.fromhex("aabb020003"), 6)


def test_offset_0_puts_the_plugin_at_its_plugin_parents_first_byte(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    # #96: the parent and the plugin start on the same byte.
    _plugin_parent(project, tmp_path, "zparent:offset=0")
    fake.frame_match = (12, bytes.fromhex("88b6020003"))
    fake.frame_offset, fake.frame_parent = 14, 992
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, doc["error"]
    packets = doc["result"]["packets"]
    assert [(p.get("through"), p["status"]) for p in packets][2] == ("zparent:offset=0", "pass")
    lower = parse_through("ethernet:ethertype=0x88b6")
    assert fake.frames == [build_frame(lower, bytes.fromhex("020003"), 2)]
    # At another offset: <parent>, at the parent's own offset.
    fake.frame_offset = 12
    code, doc = run("--model", "plugin.yaml")
    assert code == 6
    assert doc["result"]["packets"][2]["failures"][0] == {
        "attribute": "<parent>",
        "expected": "zparent at offset 14",
        "actual": "zparent at offset 12",
    }


def test_a_session_runs_through_a_plugin_parent_on_its_packet_tests_connection(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    # #96: the parent's packet test runs through tcp:dport=4433; the session's
    # packets of the plugin start at that parent's first byte.
    parent = _plugin_parent(project, tmp_path)
    (parent / "tests" / "basic.yaml").write_text(
        _PARENT_TEST.replace("ethernet:ethertype=0x88b6", "tcp:dport=4433")
    )
    (project / "tests" / "b.yaml").write_text(
        (project / "tests" / "b.yaml").read_text().replace('through: "zparent"\n', "")
    )
    _session(project, SESSION.replace("tcp:dport=4433", "zparent:offset=0", 1))
    fake.frame_match = DPORT_4433_TCP
    fake.frame_offset, fake.frame_parent = 54, 992
    code, doc = run("--model", "plugin.yaml")
    assert code == 0, (doc["error"], doc["result"]["packets"])
    (session,) = [p for p in doc["result"]["packets"] if "session" in p]
    assert (session["status"], session["attributes"], session["session"]) == ("pass", 3, 6)
    # The connection of the session through tcp:dport=4433.
    _session(project)
    test = load_test(project / "tests" / "s.yaml", "s.yaml", {"MMT_U8_DATA", "MMT_U16_DATA"})
    assert isinstance(test, SessionTest)
    records = _read(project / "build" / "test" / "session.bin")
    assert records == [(True, f.frame) for f in build_frames(test)]
    # Under TCP itself: <parent>, by the parent's label.
    _session(project, SESSION.replace("tcp:dport=4433", "zparent:offset=0", 1))
    fake.frame_parent = 354
    code, doc = run("--model", "plugin.yaml")
    assert code == 6
    (session,) = [p for p in doc["result"]["packets"] if "session" in p]
    assert session["failures"][0] == {
        "attribute": "<parent>",
        "expected": "zparent at offset 54",
        "actual": "tcp at offset 54",
        "packet": 1,
    }


@pytest.mark.parametrize(
    ("through", "message"),
    [
        ("zparent:test=zparent/other", "parent has no packet test 'zparent/other'"),
        ("zparent:port=1", "a plugin parent's keys are test and offset, not 'port'"),
        (
            "zother",
            "the parent is one of ethernet, ip, ipv6, udp, tcp or a plugin of plugins:"
            " (zparent), not zother",
        ),
    ],
)
def test_a_bad_plugin_parent_selector_is_exit_3_before_anything_is_built(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness, through: str, message: str
) -> None:
    _plugin_parent(project, tmp_path, through)
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    bad = [d for d in doc["diagnostics"] if d["code"] == "model.bad-packet-test"]
    assert bad[0]["location"]["file"] == "tests/b.yaml"
    assert message in bad[0]["message"], bad[0]["message"]
    assert fake.runs == [] and not (tmp_path / "parent" / "build").exists()


def test_a_plugin_parent_without_a_packet_test_through_mmt_dpi_is_exit_3(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    parent = _plugin_parent(project, tmp_path)
    (parent / "tests" / "basic.yaml").write_text(
        _PARENT_TEST.replace('through: "ethernet:ethertype=0x88b6"\n', "")
    )
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"
    assert (
        f"no packet test of {tmp_path / 'parent'} runs through an mmt-dpi protocol"
        in (doc["diagnostics"][-1]["message"])
    )


def test_a_plugin_named_by_its_file_is_not_a_through_parent(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    built = tmp_path / "lib" / "mmtp_zparent.so"
    built.parent.mkdir()
    built.write_text("fake\n")
    _named(project, "../lib/mmtp_zparent.so")
    _through(project, through="zparent")
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.bad-packet-test"


def test_a_bad_plugins_entry_comes_before_the_through_that_names_it(
    project: Path, tmp_path: Path, run: Run, fake: FakeHarness
) -> None:
    _named(project, "../missing")
    _through(project, through="zparent")
    code, doc = run("--model", "plugin.yaml")
    assert code == 3 and doc["error"]["code"] == "model.bad-plugin", doc["error"]
    assert _stages(doc)["build"] == "failed" and fake.runs == []


# --- output ----------------------------------------------------------------------------


def _style(tier: ColorTier = ColorTier.NONE) -> StreamStyle:
    return StreamStyle(styled=True, color=tier, unicode=True, width=80)


def test_the_view_shows_the_packets_the_meter_and_the_bench(
    project: Path, run: Run, fake: FakeHarness
) -> None:
    fake.bench = [f"sample 1000 {1000000 + n}" for n in range(10)]
    code, doc = run("--bench")
    assert code == 0, doc["error"]
    details = ["2 attributes", "2 attributes", "size: expected 4, got 7"]
    doc["result"]["packets"][2]["status"] = "fail"
    doc["result"]["summary"].update(passed=2, failed=1)
    view = test_module._view("fakeproto", doc["result"], details, _style())
    lines = view.splitlines()
    assert lines[0].startswith("╭─┐test fakeproto┌")
    row = next(x for x in lines if "fakeproto/c" in x)
    assert "✗ fail" in row and "size: expected 4, got 7" in row
    assert any("passed" in x and "67%" in x and "2 of 3 packets" in x for x in lines)
    assert any("bench" in x and "pps vs" in x for x in lines)
    assert any("samples" in x and "min " in x and "last " in x for x in lines)
    assert lines[-1].startswith("╰─┘3 packets · 1 failed · built")
    assert "\x1b" not in view


def test_plain_records_are_packet_status_detail(
    project: Path, sdk: Path, cc: Path, fake: FakeHarness, capsys: pytest.CaptureFixture[str]
) -> None:
    fake.check[2] = (2, 9)
    command = TestCommand(pkg_config_dirs=[], default_prefix="/nonexistent")
    argv = ["test", "--model", "model.pdl", "--sdk", str(sdk), "--cc", str(cc)]
    assert main(argv, commands=[command]) == 6
    out = capsys.readouterr().out
    assert out.splitlines() == [
        "fakeproto/a\tpass\t2 attributes",
        "fakeproto/b\tfail\tsize: expected 3, got 9",
        "fakeproto/c\tpass\t2 attributes",
    ]
    _through(project, "c")
    fake.frame_match = DPORT_4433
    assert main(argv, commands=[command]) == 6
    assert capsys.readouterr().out.splitlines()[-1] == (
        f"fakeproto/c through {THROUGH}\tpass\t2 attributes"
    )
