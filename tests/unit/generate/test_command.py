"""``mmt-plugin generate``: plugin.lock, --check, --force, --dry-run, removal,
``src/`` protection and the model and SDK stages, each on a tmp_path project
(``docs/design/cli.md``, sections 4, 5, 6 and 8)."""

from __future__ import annotations

import io
import json
import os
from collections.abc import Callable
from pathlib import Path
from typing import Any

import pytest
from jsonschema import Draft202012Validator

from mmt_plugin import __version__, fsio, schemas
from mmt_plugin.cli import main
from mmt_plugin.commands import generate as generate_module
from mmt_plugin.commands.generate import GenerateCommand
from mmt_plugin.fsio import sha256_file
from mmt_plugin.lock import load_schema, parse_lock
from mmt_plugin.pdl import parse
from mmt_plugin.pluginyaml import dumps
from mmt_plugin.sdk import get_bundled
from mmt_plugin.semantics import analyse
from mmt_plugin.ui.streams import ColorTier, StreamStyle

from .helpers import GOLDEN, source_text

MODEL = "pdl_conditionals"
H = "pdl_conditionals_mmt_plugin.h"
C = "pdl_conditionals_mmt_plugin.c"
PROFILE = ["--sdk-profile", "1.10.2"]

Run = Callable[..., tuple[int, dict[str, Any]]]


@pytest.fixture
def project(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    """An empty directory, the current one; ``model.pdl`` holds a corpus model."""
    monkeypatch.chdir(tmp_path)
    monkeypatch.delenv("MMT_PLUGIN_SDK_PROFILE", raising=False)
    monkeypatch.delenv("MMT_BASE", raising=False)
    (tmp_path / "model.pdl").write_text(source_text(MODEL))
    return tmp_path


@pytest.fixture
def command(tmp_path: Path) -> GenerateCommand:
    # SDK detection that finds nothing: no pkg-config file, no default prefix.
    return GenerateCommand(pkg_config_dirs=[], default_prefix=str(tmp_path / "no-sdk"))


@pytest.fixture
def run(command: GenerateCommand, capsys: pytest.CaptureFixture[str]) -> Run:
    """Run ``mmt-plugin --json generate ARGS``; the exit code and the envelope,
    checked against the envelope and result schemas."""
    envelope = Draft202012Validator(schemas.load_cli_schema(schemas.ENVELOPE))
    result = Draft202012Validator(schemas.result_schema("generate"))

    def go(*args: str) -> tuple[int, dict[str, Any]]:
        code = main(["--json", "generate", *args], commands=[command])
        out = capsys.readouterr()
        assert out.err == ""
        doc: dict[str, Any] = json.loads(out.out)
        envelope.validate(doc)
        assert doc["exit_code"] == code
        if doc["result"] is not None:
            result.validate(doc["result"])
        return code, doc

    return go


def snapshot(directory: Path) -> dict[str, tuple[str | None, int]]:
    """Every file below ``directory``: its sha256 and mtime (ns)."""
    return {
        p.relative_to(directory).as_posix(): (sha256_file(p), p.stat().st_mtime_ns)
        for p in sorted(directory.rglob("*"))
        if p.is_file()
    }


def actions(doc: dict[str, Any]) -> dict[str, str]:
    out = {f["path"]: f["action"] for f in doc["result"]["files"]}
    out[doc["result"]["lock"]["path"]] = doc["result"]["lock"]["action"]
    return out


def codes(doc: dict[str, Any]) -> list[str]:
    return [d["code"] for d in doc["diagnostics"]]


# --- writing and plugin.lock -------------------------------------------------


def test_outside_a_project_the_files_and_lock_go_to_the_output_dir(
    project: Path, run: Run
) -> None:
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0, doc["error"]
    assert actions(doc) == {
        "out/" + H: "created",
        "out/" + C: "created",
        "out/plugin.lock": "created",
    }
    for name in (H, C):
        assert (project / "out" / name).read_bytes() == (GOLDEN / MODEL / name).read_bytes()
    text = (project / "out" / "plugin.lock").read_text()
    Draft202012Validator(load_schema()).validate(json.loads(text))
    lock = parse_lock(text)
    assert lock.sdk_profile == "1.10.2" and lock.generator == "mmt-plugin"
    assert lock.model_format == "pdl"
    assert lock.model_sha256 == sha256_file(project / "model.pdl")
    assert [(f.path, f.sha256) for f in lock.files] == [
        (C, sha256_file(project / "out" / C)),
        (H, sha256_file(project / "out" / H)),
    ]
    assert doc["result"]["profile"] == "1.10.2"
    assert doc["context"]["sdk"]["profile_source"] == "--sdk-profile"
    assert doc["context"]["sdk"]["prefix"] is None  # pinned: no SDK looked for


def test_in_a_project_the_lock_is_at_the_root_and_output_defaults_to_generated(
    project: Path, run: Run
) -> None:
    (project / "plugin.yaml").write_text("# a project\n")
    code, doc = run("model.pdl", *PROFILE)
    assert code == 0, doc["error"]
    assert sorted(actions(doc)) == ["generated/" + C, "generated/" + H, "plugin.lock"]
    lock = parse_lock((project / "plugin.lock").read_text())
    assert [f.path for f in lock.files] == ["generated/" + C, "generated/" + H]
    assert not (project / "generated" / "plugin.lock").exists()


def test_a_rerun_rewrites_nothing_and_keeps_mtimes(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    for p in (project / "out").iterdir():
        os.utime(p, ns=(1_000_000_000, 1_000_000_000))
    before = snapshot(project / "out")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0
    assert set(actions(doc).values()) == {"unchanged"}
    assert snapshot(project / "out") == before


def test_two_runs_give_the_same_bytes(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "a", *PROFILE)[0] == 0
    assert run("model.pdl", "-o", "b", *PROFILE)[0] == 0
    a = {k: v[0] for k, v in snapshot(project / "a").items()}
    b = {k: v[0] for k, v in snapshot(project / "b").items()}
    assert a == b


# --- --check and --dry-run ---------------------------------------------------


def test_check_exits_0_when_up_to_date_and_7_when_stale(project: Path, run: Run) -> None:
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert not (project / "out").exists()  # nothing written
    assert set(actions(doc).values()) == {"would-create"}
    assert doc["result"]["check"] is True

    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 0 and doc["error"] is None
    assert set(actions(doc).values()) == {"unchanged"}

    # A model change: the files and the lock would change.
    before = snapshot(project / "out")
    (project / "model.pdl").write_text(source_text(MODEL).replace('offset="7"', 'offset="8"'))
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert actions(doc)["out/" + C] == "would-update"
    assert actions(doc)["out/plugin.lock"] == "would-update"
    assert snapshot(project / "out") == before


def test_check_is_stale_when_only_the_lock_would_change(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    lock = project / "out" / "plugin.lock"
    text = lock.read_text()
    other = text.replace(f'"version": "{__version__}"', '"version": "0.0.0"')  # another generator
    assert other != text
    lock.write_text(other)
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert actions(doc)["out/" + C] == "unchanged"


def test_dry_run_reports_would_actions_and_writes_nothing(project: Path, run: Run) -> None:
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--dry-run")
    assert code == 0
    assert set(actions(doc).values()) == {"would-create"}
    assert doc["result"]["dry_run"] is True
    assert not (project / "out").exists()


# --- hand-edited files, --force and removal ----------------------------------


def test_a_hand_edited_file_is_not_overwritten_without_force(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    edited = project / "out" / C
    edited.write_text(edited.read_text() + "/* my change */\n")
    # A model change too: the other file and the lock would change, but a
    # refused run writes nothing at all.
    (project / "model.pdl").write_text(source_text(MODEL).replace('offset="7"', 'offset="8"'))
    before = snapshot(project / "out")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.modified"
    assert snapshot(project / "out") == before
    (diag,) = [d for d in doc["diagnostics"] if d["code"] == "state.modified"]
    assert diag["severity"] == "error" and diag["location"]["file"] == "out/" + C

    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force")
    assert code == 0
    assert actions(doc)["out/" + C] == "updated"
    assert "my change" not in edited.read_text()
    assert codes(doc) == ["state.modified"]  # a warning: overwritten (--force)
    assert run("model.pdl", "-o", "out", *PROFILE, "--check")[0] == 0


def test_check_reports_a_hand_edited_file_as_modified(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    (project / "out" / H).write_text("/* edited */\n")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.modified"


def test_a_file_in_the_way_that_the_lock_does_not_list_is_not_overwritten(
    project: Path, run: Run
) -> None:
    (project / "out").mkdir()
    (project / "out" / H).write_text("/* someone else's */\n")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.modified"
    assert not (project / "out" / C).exists()
    assert (project / "out" / H).read_text() == "/* someone else's */\n"


def test_an_identical_file_without_a_lock_is_adopted(project: Path, run: Run) -> None:
    (project / "out").mkdir()
    (project / "out" / H).write_bytes((GOLDEN / MODEL / H).read_bytes())
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0
    assert actions(doc)["out/" + H] == "unchanged"


def _relabel(project: Path, label: str) -> None:
    (project / "model.pdl").write_text(
        source_text(MODEL).replace('label = "pdl_conditionals"', f'label = "{label}"')
    )


def test_a_file_no_longer_generated_is_removed_when_unmodified(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    _relabel(project, "renamed")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0
    assert actions(doc) == {
        "out/" + C: "removed",
        "out/" + H: "removed",
        "out/renamed_mmt_plugin.c": "created",
        "out/renamed_mmt_plugin.h": "created",
        "out/plugin.lock": "updated",
    }
    assert sorted(p.name for p in (project / "out").iterdir()) == [
        "plugin.lock",
        "renamed_mmt_plugin.c",
        "renamed_mmt_plugin.h",
    ]
    lock = parse_lock((project / "out" / "plugin.lock").read_text())
    assert [f.path for f in lock.files] == ["renamed_mmt_plugin.c", "renamed_mmt_plugin.h"]


def test_a_modified_file_no_longer_generated_is_kept_without_force(
    project: Path, run: Run
) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    (project / "out" / C).write_text("/* mine now */\n")
    _relabel(project, "renamed")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.modified"
    assert (project / "out" / C).read_text() == "/* mine now */\n"
    assert not (project / "out" / "renamed_mmt_plugin.c").exists()
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force")
    assert code == 0 and not (project / "out" / C).exists()


def test_a_locked_file_outside_the_output_dir_is_never_removed(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    outside = project / "precious.c"
    outside.write_text("/* not generated */\n")
    lock_path = project / "out" / "plugin.lock"
    data = json.loads(lock_path.read_text())
    data["files"].append({"path": "../precious.c", "sha256": sha256_file(outside)})
    lock_path.write_text(json.dumps(data))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0
    assert outside.read_text() == "/* not generated */\n"
    assert codes(doc) == ["state.kept"]
    assert [f.path for f in parse_lock(lock_path.read_text()).files] == [C, H]


def test_an_output_outside_the_project_gets_its_own_lock(
    tmp_path: Path, project: Path, run: Run
) -> None:
    # Review of #55, N10: a one-off -o elsewhere leaves the project's lock alone.
    (project / "plugin.yaml").write_text("# a project\n")
    assert run("model.pdl", *PROFILE)[0] == 0
    before = snapshot(project)
    elsewhere = tmp_path.parent / (tmp_path.name + "-elsewhere")
    code, doc = run("model.pdl", "-o", str(elsewhere), *PROFILE)
    assert code == 0, doc["error"]
    assert doc["result"]["lock"]["path"] == (elsewhere / "plugin.lock").as_posix()
    assert [f.path for f in parse_lock((elsewhere / "plugin.lock").read_text()).files] == [C, H]
    assert snapshot(project) == before
    code, doc = run("model.pdl", *PROFILE, "--check")
    assert code == 0 and codes(doc) == []


def test_a_generated_dir_linked_outside_keeps_the_project_lock(
    tmp_path: Path, project: Path, run: Run
) -> None:
    (project / "plugin.yaml").write_text("# a project\n")
    target = tmp_path.parent / (tmp_path.name + "-gen")
    target.mkdir()
    (project / "generated").symlink_to(target)
    code, doc = run("model.pdl", *PROFILE)
    assert code == 0, doc["error"]
    assert doc["result"]["lock"]["path"] == "plugin.lock"
    assert not (target / "plugin.lock").exists()


# --- what is in the way ------------------------------------------------------


@pytest.mark.parametrize("flags", [[], ["--force"], ["--check"], ["--dry-run", "--force"]])
def test_a_directory_in_place_of_a_generated_file_is_exit_7(
    project: Path, run: Run, flags: list[str]
) -> None:
    # Review of #55, N4: never internal.io, and never replaced, even with --force.
    (project / "out" / H).mkdir(parents=True)
    (project / "out" / H / "keep").write_text("mine\n")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, *flags)
    assert code == 7 and doc["error"]["code"] == "state.modified"
    (diag,) = [d for d in doc["diagnostics"] if d["severity"] == "error"]
    assert diag["code"] == "state.modified" and diag["location"]["file"] == "out/" + H
    assert "--force" not in diag["hint"] and "move or delete out/" + H in diag["hint"]
    assert (project / "out" / H / "keep").read_text() == "mine\n"
    assert not (project / "out" / C).exists() and not (project / "out" / "plugin.lock").exists()
    # The hint works.
    (project / "out" / H / "keep").unlink()
    (project / "out" / H).rmdir()
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0


@pytest.mark.parametrize("flags", [[], ["--force"], ["--check"]])
def test_a_directory_in_place_of_the_lock_is_exit_7(
    project: Path, run: Run, flags: list[str]
) -> None:
    (project / "out" / "plugin.lock").mkdir(parents=True)
    code, doc = run("model.pdl", "-o", "out", *PROFILE, *flags)
    assert code == 7 and doc["error"]["code"] == "state.invalid-lock"
    assert "--force" not in doc["error"]["hint"]
    assert "move or delete out/plugin.lock" in doc["error"]["hint"]
    assert not (project / "out" / C).exists()
    (project / "out" / "plugin.lock").rmdir()
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0


@pytest.mark.parametrize("output", ["afile", "afile/sub"])
def test_an_output_that_is_a_regular_file_is_a_usage_error(
    project: Path, run: Run, output: str
) -> None:
    (project / "afile").write_text("not a directory\n")
    code, doc = run("model.pdl", "-o", output, *PROFILE)
    assert code == 2 and doc["error"]["code"] == "usage.invalid-value"
    assert doc["error"]["message"].startswith(f"--output {output} ")
    assert (project / "afile").read_text() == "not a directory\n"


def test_a_default_output_that_is_a_file_is_a_usage_error(project: Path, run: Run) -> None:
    (project / "generated").write_text("not a directory\n")
    code, doc = run("model.pdl", *PROFILE)
    assert code == 2 and doc["error"]["code"] == "usage.invalid-value"
    assert doc["error"]["message"] == "generated is not a directory"


# --- src/ is the user's ------------------------------------------------------


@pytest.mark.parametrize("output", ["src", "src/generated", "./src/../src/x"])
def test_nothing_is_written_under_src(project: Path, run: Run, output: str) -> None:
    (project / "src").mkdir()
    code, doc = run("model.pdl", "-o", output, *PROFILE)
    assert code == 2 and doc["error"]["code"] == "usage.invalid-value"
    assert list((project / "src").iterdir()) == []


def test_an_output_dir_linked_into_src_is_refused(project: Path, run: Run) -> None:
    (project / "src").mkdir()
    (project / "out").symlink_to(project / "src")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 2 and doc["error"]["code"] == "usage.invalid-value"
    assert list((project / "src").iterdir()) == []


def test_a_locked_file_under_src_is_never_removed(project: Path, run: Run) -> None:
    (project / "plugin.yaml").write_text("# a project\n")
    assert run("model.pdl", *PROFILE)[0] == 0
    (project / "src").mkdir()
    user = project / "src" / "t_impl.c"
    user.write_text("/* user code */\n")
    data = json.loads((project / "plugin.lock").read_text())
    data["files"].append({"path": "src/t_impl.c", "sha256": sha256_file(user)})
    (project / "plugin.lock").write_text(json.dumps(data))
    code, doc = run("model.pdl", *PROFILE)
    assert code == 0 and user.read_text() == "/* user code */\n"
    assert codes(doc) == ["state.kept"]


# --- an interrupted run ------------------------------------------------------


def test_an_interrupted_run_leaves_the_previous_state_recoverable(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    old_lock = (project / "out" / "plugin.lock").read_bytes()
    (project / "model.pdl").write_text(source_text(MODEL).replace('offset="7"', 'offset="8"'))
    real = fsio.write_atomic
    calls: list[Path] = []

    def interrupted(path: Path | str, data: bytes | str, **kwargs: Any) -> Any:
        calls.append(Path(path))
        if len(calls) == 2:
            raise KeyboardInterrupt
        return real(path, data, **kwargs)

    monkeypatch.setattr(generate_module, "write_atomic", interrupted)
    code, _ = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 130
    # The journal was written; the lock is the old one: it is written last.
    assert calls[0] == project / "out" / "plugin.lock.pending"
    assert (project / "out" / "plugin.lock").read_bytes() == old_lock
    assert not [p for p in (project / "out").iterdir() if p.name.endswith(".tmp")]
    monkeypatch.setattr(generate_module, "write_atomic", real)
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7  # the old lock shows what changed
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0, doc["error"]
    assert run("model.pdl", "-o", "out", *PROFILE, "--check")[0] == 0
    assert not (project / "out" / "plugin.lock.pending").exists()


def _interrupt_at(monkeypatch: pytest.MonkeyPatch, n: int) -> list[Path]:
    """Make generate's ``n``-th write raise ``KeyboardInterrupt`` (SIGINT
    between two writes); the paths it was asked to write."""
    real = fsio.write_atomic
    calls: list[Path] = []

    def interrupted(path: Path | str, data: bytes | str, **kwargs: Any) -> Any:
        calls.append(Path(path))
        if len(calls) == n:
            raise KeyboardInterrupt
        return real(path, data, **kwargs)

    monkeypatch.setattr(generate_module, "write_atomic", interrupted)
    return calls


def _resume(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(generate_module, "write_atomic", fsio.write_atomic)


def _moved(offset: str) -> str:
    return source_text(MODEL).replace('offset="7"', f'offset="{offset}"')


@pytest.mark.parametrize("rerun", ["previous", "new"])
def test_a_run_interrupted_between_two_file_writes_needs_no_force(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch, rerun: str
) -> None:
    # Review of #55, N2: the journal (plugin.lock.pending) lists each file
    # as it was and as the run writes it, so neither model's next run takes
    # the half-written set for a hand edit.
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    previous = snapshot(project / "out")
    (project / "model.pdl").write_text(_moved("8"))
    calls = _interrupt_at(monkeypatch, 3)  # the journal, the .c, then the .h
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 130
    out = project / "out"
    assert calls == [out / "plugin.lock.pending", out / C, out / H]
    assert snapshot(out)[C] != previous[C] and snapshot(out)[H] == previous[H]
    _resume(monkeypatch)

    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert "state.modified" not in codes(doc)
    if rerun == "previous":
        (project / "model.pdl").write_text(source_text(MODEL))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0, doc["error"]
    assert codes(doc) == []
    assert not (out / "plugin.lock.pending").exists()
    assert run("model.pdl", "-o", "out", *PROFILE, "--check")[0] == 0
    if rerun == "previous":
        assert {k: v[0] for k, v in snapshot(out).items()} == {
            k: v[0] for k, v in previous.items()
        }


def test_runs_interrupted_twice_then_a_third_model_need_no_force(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    # The second run stops right after its journal, so the .c is still the
    # first run's: the second journal must list it as it was.
    for offset, n in (("8", 3), ("9", 2)):
        (project / "model.pdl").write_text(_moved(offset))
        _interrupt_at(monkeypatch, n)
        assert run("model.pdl", "-o", "out", *PROFILE)[0] == 130
        _resume(monkeypatch)
    (project / "model.pdl").write_text(_moved("10"))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0 and codes(doc) == []


def test_a_rerun_interrupted_again_keeps_the_first_journal(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    # The first run writes the .c and stops before the .h; the second, of
    # the same model, leaves the .c as it is and stops before the .h too:
    # its journal must still list the .c the first run wrote, for the
    # previous model's run.
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    # A new alias changes both files.
    (project / "model.pdl").write_text(source_text(MODEL).replace('"tail"', '"tailx"'))
    out = project / "out"
    for _ in range(2):
        calls = _interrupt_at(monkeypatch, 3)
        assert run("model.pdl", "-o", "out", *PROFILE)[0] == 130
        assert calls == [out / "plugin.lock.pending", out / C, out / H]
        _resume(monkeypatch)
    (project / "model.pdl").write_text(source_text(MODEL))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0 and codes(doc) == []


def test_an_interrupted_force_run_does_not_adopt_the_hand_edit(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    edited = project / "out" / C
    edited.write_text("/* mine */\n")
    _interrupt_at(monkeypatch, 2)  # right after the journal
    assert run("model.pdl", "-o", "out", *PROFILE, "--force")[0] == 130
    _resume(monkeypatch)
    assert edited.read_text() == "/* mine */\n"
    (project / "model.pdl").write_text(_moved("8"))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.modified"
    assert edited.read_text() == "/* mine */\n"


def test_a_directory_in_place_of_the_journal_is_exit_7(project: Path, run: Run) -> None:
    (project / "out" / "plugin.lock.pending").mkdir(parents=True)
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.invalid-lock"
    assert "move or delete out/plugin.lock.pending" in doc["error"]["hint"]


def test_a_run_interrupted_while_removing_needs_no_force(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    # The new files are written, the old ones not yet removed: the previous
    # model's run takes the new files, which its lock does not list, back.
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    _relabel(project, "renamed")
    real_unlink = Path.unlink

    def unlink(self: Path, missing_ok: bool = False) -> None:
        raise KeyboardInterrupt

    monkeypatch.setattr(Path, "unlink", unlink)
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 130
    monkeypatch.setattr(Path, "unlink", real_unlink)
    assert (project / "out" / "renamed_mmt_plugin.c").exists()
    (project / "model.pdl").write_text(source_text(MODEL))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0 and codes(doc) == []
    assert sorted(p.name for p in (project / "out").iterdir()) == [C, H, "plugin.lock"]


def test_an_unreadable_journal_is_ignored(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    (project / "out" / "plugin.lock.pending").write_text("{not json")
    # A leftover journal is drift: generate would remove it.
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--check")
    assert code == 7 and doc["error"]["code"] == "state.stale"
    assert codes(doc) == []
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0 and not (project / "out" / "plugin.lock.pending").exists()


# --- the model stage ---------------------------------------------------------


def test_a_model_on_stdin_is_named_stdin(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    text = source_text(MODEL).replace('data_len="1" offset="7"', 'data_len="1" offset="7x"')
    monkeypatch.setattr("sys.stdin", io.TextIOWrapper(io.BytesIO(text.encode())))
    code, doc = run("-", "-o", "out", *PROFILE)
    assert code == 3
    assert doc["diagnostics"][0]["location"]["file"] == "<stdin>"
    monkeypatch.setattr("sys.stdin", io.TextIOWrapper(io.BytesIO(source_text(MODEL).encode())))
    code, doc = run("-", "-o", "out", *PROFILE)
    assert code == 0 and doc["result"]["model"] == "<stdin>"


def _plugin_yaml(sdk_profile: str | None = None) -> str:
    """MODEL as plugin.yaml."""
    profile = get_bundled("1.10.2")
    assert profile is not None
    analysed = analyse(parse(source_text(MODEL), filename="model.pdl"), profile=profile)[0]
    assert analysed is not None
    return dumps(analysed, sdk_profile=sdk_profile)


@pytest.mark.parametrize("args", [[], ["plugin.yaml"], ["model.yml", "--model-format", "yaml"]])
def test_a_plugin_yaml_model_generates_the_same_files(
    project: Path, run: Run, args: list[str]
) -> None:
    (project / "plugin.yaml").write_text(_plugin_yaml())
    (project / "model.yml").write_text(_plugin_yaml())
    code, doc = run(*args, *PROFILE)
    assert code == 0, doc["error"]
    assert doc["result"]["format"] == "yaml"
    for name in (H, C):
        golden = (GOLDEN / MODEL / name).read_bytes()
        assert (project / "generated" / name).read_bytes() == golden
    lock = json.loads((project / "plugin.lock").read_text())
    assert lock["model"]["format"] == "yaml"


def test_the_default_model_is_plugin_yaml(project: Path, run: Run) -> None:
    code, doc = run(*PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.unreadable"
    assert "plugin.yaml" in doc["error"]["message"]


def test_plugin_yaml_pins_the_profile(
    project: Path, run: Run, monkeypatch: pytest.MonkeyPatch
) -> None:
    # sdk.profile pins the profile, below --sdk-profile and the environment;
    # with a pin and no --sdk, no SDK is looked for.
    (project / "plugin.yaml").write_text(_plugin_yaml("1.10.2"))
    code, doc = run()
    assert code == 0, doc["error"]
    assert doc["context"]["sdk"]["profile_source"] == "plugin.yaml"
    assert doc["context"]["sdk"]["prefix"] is None
    assert not [d for d in doc["diagnostics"] if d["code"] == "sdk.profile-default"]
    (project / "plugin.yaml").write_text(_plugin_yaml("9.9.9"))
    code, doc = run()
    assert code == 4 and doc["error"]["code"] == "sdk.profile-not-found"
    assert "plugin.yaml" in doc["error"]["message"]
    code, doc = run(*PROFILE)
    assert code == 0 and doc["context"]["sdk"]["profile_source"] == "--sdk-profile"
    monkeypatch.setenv("MMT_PLUGIN_SDK_PROFILE", "1.10.2")
    code, doc = run()
    assert code == 0 and doc["context"]["sdk"]["profile_source"] == "MMT_PLUGIN_SDK_PROFILE"


def test_a_plugin_yaml_error_is_exit_3_at_its_node(project: Path, run: Run) -> None:
    (project / "plugin.yaml").write_text(_plugin_yaml().replace("type: MMT_U8_DATA", "type: U8"))
    code, doc = run(*PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.schema"
    first = doc["diagnostics"][0]
    assert first["code"] == "model.schema" and first["location"]["file"] == "plugin.yaml"
    assert first["location"]["column"] == 11
    assert not (project / "generated").exists()
    # A PDL v1 file read as YAML is a YAML error.
    (project / "model.pdl").write_text(source_text(MODEL))
    code, doc = run("model.pdl", "--model-format", "yaml", *PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.yaml-syntax"


def _with_claimed_layer(text: str) -> str:
    """plugin.yaml ``text`` with ``process_claimed_layer: true`` (#167)."""
    head, sep, rest = text.partition("\nprotocol:\n")
    assert sep
    return f"{head}{sep}  process_claimed_layer: true\n{rest}"


def test_process_claimed_layer_calls_the_sdk_before_register_protocol(
    project: Path, run: Run
) -> None:
    (project / "plugin.yaml").write_text(_with_claimed_layer(_plugin_yaml("1.11.0")))
    code, doc = run()
    assert code == 0, doc["error"]
    source = (project / "generated" / C).read_text()
    call = (
        "    if (!mmt_protocol_set_process_claimed_layer(protocol_struct, true)) {\n"
        '        mmt_log_error("init_'
    )
    assert source.count(call) == 1
    assert source.index(call) < source.index("    if (!register_protocol(protocol_struct, ")
    # Without the key, 1.11.0 generates what 1.10.2 does, but for the profile
    # named in the comments.
    (project / "plugin.yaml").write_text(_plugin_yaml("1.11.0"))
    code, doc = run()
    assert code == 0, doc["error"]
    for name in (H, C):
        golden = (GOLDEN / MODEL / name).read_text()
        assert (project / "generated" / name).read_text() == golden.replace(
            "(SDK profile 1.10.2)", "(SDK profile 1.11.0)"
        )


def test_process_claimed_layer_needs_a_profile_that_has_it(project: Path, run: Run) -> None:
    text = _with_claimed_layer(_plugin_yaml("1.10.2"))
    (project / "plugin.yaml").write_text(text)
    code, doc = run()
    assert code == 3 and doc["error"]["code"] == "model.sdk-feature"
    (d,) = doc["diagnostics"]
    assert d["code"] == "model.sdk-feature"
    assert d["message"] == (
        "process_claimed_layer needs mmt_protocol_set_process_claimed_layer(), which SDK"
        " profile 1.10.2 does not have (mmt-dpi 1.11.0 added it)"
    )
    assert "sdk.profile 1.11.0" in d["hint"]
    line = text.splitlines().index("  process_claimed_layer: true") + 1
    assert (d["location"]["file"], d["location"]["line"]) == ("plugin.yaml", line)
    assert not (project / "generated").exists()


def test_an_sdk_id_or_name_conflict_is_exit_3_with_no_output(project: Path, run: Run) -> None:
    (project / "model.pdl").write_text(source_text("tpkt"))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 3 and doc["error"]["code"] in ("model.id-taken", "model.name-taken")
    assert sorted(codes(doc)) == ["model.id-taken", "model.name-taken"]
    assert not (project / "out").exists()


def test_a_syntax_error_is_exit_3_with_no_output(project: Path, run: Run) -> None:
    (project / "model.pdl").write_text(source_text("ethernet"))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.syntax.unknown-type"
    assert doc["diagnostics"][0]["location"]["file"] == "model.pdl"
    assert not (project / "out").exists()


def test_an_unreadable_model_is_exit_3(project: Path, run: Run) -> None:
    code, doc = run("missing.pdl", *PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.unreadable"
    (project / "bad.pdl").write_bytes(b"Protocol {\xff")
    code, doc = run("bad.pdl", *PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.unreadable"
    code, doc = run(".", *PROFILE)
    assert code == 3 and doc["error"]["code"] == "model.unreadable"


def test_an_invalid_lock_is_exit_7_unless_force(project: Path, run: Run) -> None:
    (project / "out").mkdir()
    (project / "out" / "plugin.lock").write_text("{not json")
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and doc["error"]["code"] == "state.invalid-lock"
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force")
    assert code == 0 and codes(doc) == ["state.invalid-lock"]
    parse_lock((project / "out" / "plugin.lock").read_text())


def test_a_lock_from_a_newer_generator_is_refused(project: Path, run: Run) -> None:
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    lock = project / "out" / "plugin.lock"
    lock.write_text(lock.read_text().replace('"lock_version": 1', '"lock_version": 2'))
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 7 and "newer mmt-plugin" in doc["error"]["message"]


# --- the SDK stage and --strict ----------------------------------------------


def test_without_an_sdk_or_a_pin_the_newest_profile_is_used_with_a_warning(
    project: Path, run: Run
) -> None:
    code, doc = run("model.pdl", "-o", "out")
    assert code == 0 and codes(doc) == ["sdk.profile-default"]
    assert doc["context"]["sdk"]["profile_source"] == "default"
    code, doc = run("model.pdl", "-o", "out2", "--strict")
    assert code == 4 and doc["error"]["code"] == "sdk.profile-default"
    assert not (project / "out2").exists()


def test_the_profile_of_an_sdk_prefix(
    project: Path, run: Run, make_prefix: Callable[..., Path]
) -> None:
    prefix = make_prefix(project / "sdk")
    code, doc = run("model.pdl", "-o", "out", "--sdk", str(prefix))
    assert code == 0, doc["error"]
    assert doc["context"]["sdk"]["profile_source"] == "sdk"
    assert doc["context"]["sdk"]["source"] == "--sdk"
    code, doc = run("model.pdl", "-o", "out", "--sdk", str(project / "nothing"))
    assert code == 4 and doc["error"]["code"] == "sdk.invalid-prefix"
    code, doc = run("model.pdl", "-o", "out", "--sdk-profile", "9.9")
    assert code == 4 and doc["error"]["code"] == "sdk.profile-not-found"


def test_strict_fails_on_a_model_warning_with_its_class(project: Path, run: Run) -> None:
    text = source_text(MODEL).replace(' scope="SCOPE_PACKET"', "", 1)  # model.default-scope
    (project / "model.pdl").write_text(text)
    code, doc = run("model.pdl", "-o", "out", *PROFILE)
    assert code == 0 and codes(doc) == ["model.default-scope"]
    code, doc = run("model.pdl", "-o", "out2", *PROFILE, "--strict")
    assert code == 3 and doc["error"]["code"] == "model.default-scope"
    assert not (project / "out2").exists()


def test_strict_fails_on_a_warning_of_the_plan_before_writing(project: Path, run: Run) -> None:
    # Review of #55, N3: state.kept is found while planning; --strict fails on it.
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    outside = project / "precious.c"
    outside.write_text("/* not generated */\n")
    lock_path = project / "out" / "plugin.lock"
    data = json.loads(lock_path.read_text())
    data["files"].append({"path": "../precious.c", "sha256": sha256_file(outside)})
    lock_path.write_text(json.dumps(data))
    (project / "model.pdl").write_text(_moved("8"))
    before = snapshot(project)
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--strict")
    assert code == 7 and doc["error"]["code"] == "state.kept"
    assert codes(doc) == ["state.kept"]
    assert snapshot(project) == before
    assert {a for a in actions(doc).values()} <= {"would-update", "unchanged"}


def test_strict_fails_on_the_force_warnings(project: Path, run: Run) -> None:
    (project / "out").mkdir()
    (project / "out" / "plugin.lock").write_text("{not json")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force", "--strict")
    assert code == 7 and doc["error"]["code"] == "state.invalid-lock"
    assert not (project / "out" / C).exists()
    assert run("model.pdl", "-o", "out", *PROFILE, "--force")[0] == 0
    edited = project / "out" / C
    edited.write_text("/* mine */\n")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force", "--strict")
    assert code == 7 and doc["error"]["code"] == "state.modified"
    assert edited.read_text() == "/* mine */\n"
    (diag,) = doc["diagnostics"]
    assert diag["message"] == "was edited since generate wrote it: would be overwritten (--force)"


@pytest.mark.parametrize("flag", ["--check", "--dry-run"])
def test_force_says_would_be_when_nothing_is_written(project: Path, run: Run, flag: str) -> None:
    # Review of #55, N11.
    assert run("model.pdl", "-o", "out", *PROFILE)[0] == 0
    (project / "out" / C).write_text("/* mine */\n")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force", flag)
    assert code == (7 if flag == "--check" else 0)
    (diag,) = doc["diagnostics"]
    assert diag["message"] == "was edited since generate wrote it: would be overwritten (--force)"
    assert (project / "out" / C).read_text() == "/* mine */\n"
    _relabel(project, "renamed")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force", flag)
    assert [d["message"] for d in doc["diagnostics"]] == [
        "no longer generated, and edited since generate wrote it: would be removed (--force)"
    ]
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force")
    assert [d["message"] for d in doc["diagnostics"]] == [
        "no longer generated, and edited since generate wrote it: removed (--force)"
    ]


def test_the_ignored_lock_warning_names_the_lock_once(project: Path, run: Run) -> None:
    (project / "out").mkdir()
    (project / "out" / "plugin.lock").write_text("{not json")
    code, doc = run("model.pdl", "-o", "out", *PROFILE, "--force")
    assert code == 0
    (diag,) = doc["diagnostics"]
    assert diag["location"]["file"] == "out/plugin.lock"
    assert diag["message"].startswith("not JSON: ")
    assert diag["message"].endswith(": ignored (--force)")


# --- human output ------------------------------------------------------------


def test_plain_records_are_action_tab_path(
    project: Path, command: GenerateCommand, capsys: pytest.CaptureFixture[str]
) -> None:
    assert main(["generate", "model.pdl", "-o", "out", *PROFILE], commands=[command]) == 0
    out = capsys.readouterr().out
    assert out.splitlines() == [
        f"created\tout/{C}",
        f"created\tout/{H}",
        "created\tout/plugin.lock",
    ]


def test_the_styled_view_is_a_generate_box() -> None:
    files = [
        {"path": "generated/x.c", "action": "created", "sha256": "0" * 64},
        {"path": "generated/x.h", "action": "unchanged", "sha256": "0" * 64},
    ]
    lock = {"path": "plugin.lock", "action": "updated", "sha256": "0" * 64}
    st = StreamStyle(styled=True, color=ColorTier.NONE, unicode=True, width=60)
    text = generate_module._view("x", files, lock, False, st)
    lines = text.splitlines()
    assert lines[0].startswith("╭─┐generate x┌")
    assert "● created    generated/x.c" in text
    assert "● unchanged  generated/x.h" in text
    assert "▲ updated    plugin.lock" in text
    assert "3 files · 1 created · 1 updated · 1 unchanged" in lines[-1]
    stale = [{**f, "action": "would-update"} for f in files]
    text = generate_module._view("x", stale, lock, True, st)
    (row,) = [line for line in text.splitlines() if "generated/x.c" in line]
    assert "✗ stale" in row
    assert "3 files · 1 updated · 2 stale" in text.splitlines()[-1]
    assert "\x1b" not in text
