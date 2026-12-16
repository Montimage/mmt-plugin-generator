"""The PostgreSQL example's synthetic captures (#192).

They are generated, never recorded: ``examples/postgresql/tests/make_pcaps.py``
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
PROJECT = REPO / "examples" / "postgresql"
NAMES = (
    "postgresql-md5-copy.pcap",
    "postgresql-scram-auth.pcap",
    "postgresql-truncated-copy.pcap",
    "postgresql-holed-messages.pcap",
    "negative-controls.pcap",
)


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


def test_the_scram_client_first_carries_its_gs2_header() -> None:
    """RFC 5802: the transmitted client-first-message is the GS2 header and
    the client-first-message-bare (``n,,n=user,r=...`` in its example), the
    AuthMessage signs the bare part only, and ``c=biws`` is base64 of the
    same ``n,,`` header."""
    spec = importlib.util.spec_from_file_location(
        "make_pcaps", PROJECT / "tests" / "make_pcaps.py"
    )
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    for user in ("appuser", "bad"):
        client_first, _server_first, client_final, _server_final = module.scram_exchange_bytes(
            user, "not-a-real-password"
        )
        assert client_first.startswith(b"n,,n=" + user.encode() + b",r=")
        assert client_first[2:].startswith(b",n=")  # the GS2 header ends at the second comma
        assert client_final.startswith(b"c=biws,r=")
    data = (PROJECT / "tests" / "pcaps" / "postgresql-scram-auth.pcap").read_bytes()
    assert b"n,,n=appuser,r=syntheticclientnonce" in data
    assert b"n,,n=bad,r=syntheticclientnonce" in data


def test_the_truncated_capture_has_one_capture_truncated_frame() -> None:
    """Exactly one record of the truncated COPY capture is cut: its captured
    length is shorter than its wire length, a snaplen cut on the wire."""
    data = (PROJECT / "tests" / "pcaps" / "postgresql-truncated-copy.pcap").read_bytes()
    pos = 24  # the classic pcap header
    truncated = []
    frames = 0
    while pos < len(data):
        _sec, _usec, incl, orig = struct.unpack("<IIII", data[pos : pos + 16])
        frames += 1
        if incl != orig:
            truncated.append((frames, incl, orig))
        pos += 16 + incl
    assert pos == len(data)
    (cut,) = truncated
    _frame, incl, orig = cut
    assert orig - incl == 397  # the hole the generator documents, in payload bytes
    assert b"COPY 1000\0" in data  # the stream carries the completion past the hole


def test_the_holed_messages_capture_cuts_a_keyword_and_a_tag() -> None:
    """Exactly two records of the holed-messages capture are cut (#192): the
    first inside the simple query's leading keyword, the second inside the
    CommandComplete's row digits. The capture bytes never carry the whole
    wire keyword or the whole wire tag — without that the regression test
    would pass vacuously — but they carry the captured prefixes and the
    complete messages past the holes."""
    data = (PROJECT / "tests" / "pcaps" / "postgresql-holed-messages.pcap").read_bytes()
    pos = 24  # the classic pcap header
    holes = []
    while pos < len(data):
        _sec, _usec, incl, orig = struct.unpack("<IIII", data[pos : pos + 16])
        if incl != orig:
            holes.append(orig - incl)
        pos += 16 + incl
    assert pos == len(data)
    # The query frame keeps the header and "SEL" of its 42 wire payload
    # bytes (hole 34), the completion frame the header and "COPY 10" of its
    # 15 (hole 3): the holes the generator documents, in payload bytes.
    assert holes == [34, 3]
    assert b"SEL" in data and b"COPY 10" in data  # the captured prefixes
    assert b"SELECT" not in data  # the wire keyword's bytes are never all captured
    assert b"COPY 1000" not in data  # nor the wire tag's digits
    assert b"INSERT INTO metrics VALUES (1)\0" in data  # the complete query past the hole
    assert b"UPDATE 5\0" in data  # the complete completion past the hole
