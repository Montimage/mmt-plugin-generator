#!/usr/bin/env python3
"""Validate the recorded Kafka lab captures of this example (#201).

Usage: validate_recorded.py [tests/recorded]

The first line of ``tshark --version`` must equal the manifest's
``tshark_version`` exactly: the pinned tshark is part of the check, not
an incidental detail of it (``check_pcaps.sh`` puts the pinned
netshoot-image tshark on PATH for this).

For every capture manifest.json records, checks its sha256, then asks
tshark (on PATH) that the required api keys are present — Produce (0),
Fetch (1), Metadata (3), OffsetCommit (8), OffsetFetch (9), FindCoordinator
(10), JoinGroup (11), Heartbeat (12), LeaveGroup (13), SyncGroup (14) and
ApiVersions (18) — that error code 3 (UNKNOWN_TOPIC_OR_PARTITION) occurs,
and that no frame tshark calls malformed belongs to a supported api key.

Exit codes: 0 valid, 1 a check failed, 2 usage, 3 tshark not on PATH.
"""

from __future__ import annotations

import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

REQUIRED_KEYS = {0, 1, 3, 8, 9, 10, 11, 12, 13, 14, 18}
REQUIRED_ERROR = "3"


def tshark(capture: Path, args: list[str]) -> str:
    done = subprocess.run(
        ["tshark", "-n", "-r", str(capture), *args],
        capture_output=True,
        text=True,
        check=False,
    )
    if done.returncode != 0:
        print(f"validate_recorded: tshark failed: {done.stderr.strip()}", file=sys.stderr)
        sys.exit(3)
    return done.stdout


def main() -> int:
    directory = Path(sys.argv[1]) if len(sys.argv) > 1 else Path(__file__).parent / "recorded"
    manifest = json.loads((directory / "manifest.json").read_text("utf-8"))
    if shutil.which("tshark") is None:
        print("validate_recorded: tshark is not on PATH", file=sys.stderr)
        return 3
    problems: list[str] = []
    version = subprocess.run(["tshark", "--version"], capture_output=True, text=True, check=False)
    if version.returncode != 0:
        print(
            f"validate_recorded: tshark --version failed: {version.stderr.strip()}",
            file=sys.stderr,
        )
        return 3
    first_line = version.stdout.splitlines()[0] if version.stdout.strip() else ""
    expected = manifest["tshark_version"]
    if first_line != expected:
        problems.append(f"tshark version {first_line!r} != manifest {expected!r}")
    for name, entry in manifest["captures"].items():
        capture = directory / name
        if not capture.is_file():
            problems.append(f"{name}: missing")
            continue
        digest = hashlib.sha256(capture.read_bytes()).hexdigest()
        if digest != entry["sha256"]:
            problems.append(f"{name}: sha256 {digest} != manifest {entry['sha256']}")
            continue
        out = tshark(
            capture, ["-Y", "kafka && kafka.api_key", "-T", "fields", "-e", "kafka.api_key"]
        )
        keys = {int(k) for line in out.splitlines() for k in line.split(",") if k}
        missing = REQUIRED_KEYS - keys
        if missing:
            problems.append(f"{name}: api keys missing: {sorted(missing)}")
        errors = tshark(
            capture, ["-Y", f"kafka.error=={REQUIRED_ERROR}", "-T", "fields", "-e", "frame.number"]
        ).split()
        if not errors:
            problems.append(f"{name}: no frame carries error code {REQUIRED_ERROR}")
        malformed = tshark(
            capture,
            ["-Y", "_ws.malformed && kafka.api_key", "-T", "fields", "-e", "kafka.api_key"],
        )
        bad = {int(k) for line in malformed.splitlines() for k in line.split(",") if k}
        bad &= REQUIRED_KEYS
        if bad:
            problems.append(f"{name}: malformed frames on supported api keys {sorted(bad)}")
    if problems:
        for p in problems:
            print(f"FAIL: {p}", file=sys.stderr)
        return 1
    print("PASS: recorded captures match the manifest and carry the required Kafka APIs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
