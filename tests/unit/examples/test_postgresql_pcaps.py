"""The PostgreSQL example's synthetic captures (#192).

They are generated, never recorded: ``examples/postgresql/tests/make_pcaps.py``
must rewrite the committed captures byte for byte, so the capture bytes stay
reviewable through the script and the committed files stay reproducible.
"""

from __future__ import annotations

import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
PROJECT = REPO / "examples" / "postgresql"
NAMES = ("postgresql-md5-copy.pcap", "postgresql-scram-auth.pcap", "negative-controls.pcap")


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


def test_the_copy_capture_has_at_least_one_thousand_rows() -> None:
    """The COPY capture carries rows 1 to 1000 in the synthetic CSV stream."""
    data = (PROJECT / "tests" / "pcaps" / "postgresql-md5-copy.pcap").read_bytes()
    assert b"1,synthetic\n" in data
    assert b"1000,synthetic\n" in data
    assert b"COPY 1000\0" in data
