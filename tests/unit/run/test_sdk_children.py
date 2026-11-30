"""Plugin children with mmt-dpi 1.11.0 (#167), against a real SDK.

mmt-dpi 1.11.0 (Montimage/mmt-dpi#118) added two opt-in calls for a plugin
attached under another plugin, which #96 needs:

- ``register_classification_function_with_parent_protocol_deferred()``: a
  child whose plugin file sorts before its parent's (``mmtp_achild.so``,
  ``mmtp_zparent.so``: mmt-dpi loads a directory in file name order)
  still attaches; with the immediate call its ``init_proto()`` fails, and
  the load with it;
- plugin.yaml's ``process_claimed_layer`` (generated
  ``mmt_protocol_set_process_claimed_layer()``): the parent's layer is
  processed from the packet its classifier claims it on, so the child is
  classified on a flow of fewer than 40 packets; without it, not.

``mmt-plugin run`` links each plugin under its own file name, so the
directory it loads has mmt-dpi's real order. The SDK is an extracted mmt-dpi
1.11.0 package, a private prefix (never ``/opt/mmt``)::

    MMT_GOLDEN_SDK=<dir>/opt/mmt uv run pytest tests/unit/run/test_sdk_children.py

Without ``MMT_GOLDEN_SDK`` the tests skip, unless
``MMT_REQUIRE_GOLDEN_COMPILE=1`` (CI's "Generated code" job) makes them fail;
an SDK whose profile lacks the calls (1.10.2) skips them.
"""

from __future__ import annotations

import json
import os
import shutil
from pathlib import Path
from typing import Any

import pytest

from mmt_plugin.cli import main
from mmt_plugin.sdk.detect import read_version
from mmt_plugin.sdk.resolve import find_bundled

from . import fakes

samples = fakes.SAMPLES

SDK_ENV = "MMT_GOLDEN_SDK"
CC_ENV = "MMT_GOLDEN_CC"
REQUIRE_ENV = "MMT_REQUIRE_GOLDEN_COMPILE"
#: The profile with the two calls.
PROFILE = "1.11.0"
PORT = 9999
PARENT_ID, CHILD_ID = 961, 962
DEFERRED = "register_classification_function_with_parent_protocol_deferred"
IMMEDIATE = "register_classification_function_with_parent_protocol"

#: The child's code: under the parent, every segment with the child's
#: 4-byte header after the parent's.
CHILD_IMPL = """\
#include <stdbool.h>
#include <string.h>

#include "data_defs.h"
#include "plugin_defs.h"

#include "achild_mmt_plugin.h"

static mmt_classify_verdict_t classify_under_zparent(ipacket_t *ipacket, unsigned index)
{
    unsigned offset = (unsigned)get_packet_offset_at_index(ipacket, index);
    classified_proto_t next;

    if (offset > ipacket->p_hdr->caplen || ipacket->p_hdr->caplen - offset < 8) {
        return MMT_CLASSIFY_SKIP;
    }
    memset(&next, 0, sizeof(next));
    next.proto_id = PROTO_ACHILD;
    next.offset = 4;
    next.status = Classified;
    if (!set_classified_proto(ipacket, index + 1, next)) {
        return MMT_CLASSIFY_SKIP;
    }
    return MMT_CLASSIFY_MATCHED;
}

int achild_hook_register_parents(protocol_t *protocol_struct)
{
    (void)protocol_struct;
    return REGISTRATION ? 1 : 0;
}
"""


def _skip_or_fail(why: str) -> None:
    if os.environ.get(REQUIRE_ENV) == "1":
        pytest.fail(f"{REQUIRE_ENV}=1 but {why}")
    pytest.skip(why)


def _sdk() -> Path:
    prefix = os.environ.get(SDK_ENV, "")
    if not prefix:
        _skip_or_fail(f"{SDK_ENV} is not set (an extracted mmt-dpi prefix)")
    version = read_version(prefix)
    bundled = None if version is None else find_bundled(version)
    if bundled is None:
        _skip_or_fail(f"no bundled profile for the SDK at {prefix} ({version})")
    elif bundled != PROFILE:
        pytest.skip(f"mmt-dpi {version}: the calls need profile {PROFILE}")
    return Path(prefix)


def _cc() -> str:
    cc = os.environ.get(CC_ENV, "gcc")
    if shutil.which(cc) is None:
        _skip_or_fail(f"{cc} is not installed")
    return cc


def _cli(*argv: str, capsys: pytest.CaptureFixture[str]) -> tuple[int, dict[str, Any]]:
    code = main(["--json", *argv])
    doc: dict[str, Any] = json.loads(capsys.readouterr().out)
    assert doc["exit_code"] == code
    return code, doc


def _projects(
    tmp_path: Path, capsys: pytest.CaptureFixture[str], *, claimed: bool, registration: str
) -> tuple[Path, Path]:
    """The parent (``zparent``, above TCP port 9999, with or without
    ``process_claimed_layer``) and the child (``achild``, attached under it
    with ``registration``), made by init."""
    parent, child = tmp_path / "zparent", tmp_path / "achild"
    for label, pid, args in (
        ("zparent", PARENT_ID, ["--parent", f"tcp:port={PORT}"]),
        ("achild", CHILD_ID, []),
    ):
        code, doc = _cli(
            "init",
            label,
            "--id",
            str(pid),
            "--dir",
            str(tmp_path / label),
            "--sdk-profile",
            PROFILE,
            *args,
            capsys=capsys,
        )
        assert code == 0, doc["error"]
    model = parent / "plugin.yaml"
    text = model.read_text()
    flag = "  process_claimed_layer: true\n" if claimed else ""
    model.write_text(text.replace("  encoding: network", f"{flag}  encoding: network", 1))
    model = child / "plugin.yaml"
    model.write_text(
        model.read_text() + 'parents:\n  - protocol: zparent\nplugins:\n  - "../zparent"\n'
    )
    call = f"{registration}({PARENT_ID}, " + (
        "PROTO_ACHILD, classify_under_zparent, 5)"
        if registration == DEFERRED
        else "classify_under_zparent, 5)"
    )
    (child / "src" / "achild_impl.c").write_text(CHILD_IMPL.replace("REGISTRATION", call))
    for project in (parent, child):
        code, doc = _cli(
            "-C", str(project), "build", "--sdk", str(_sdk()), "--cc", _cc(), capsys=capsys
        )
        assert code == 0, (doc["error"], doc["diagnostics"])
    return parent, child


def _capture(tmp_path: Path) -> Path:
    """One TCP connection to port 9999: the handshake, then 3 segments each
    way, each a parent header and a child header: 9 packets."""
    frames = [
        samples.tcp4(40000, PORT, b"", seq=1, flags=0x02),
        samples.tcp4(PORT, 40000, b"", seq=1, flags=0x12, reply=True),
        samples.tcp4(40000, PORT, b"", seq=2, flags=0x10),
    ]
    for n in range(3):
        payload = bytes([1, n, 0, 8, 1, n, 0, 4])
        frames.append(samples.tcp4(40000, PORT, payload, seq=2 + 8 * n))
        frames.append(samples.tcp4(PORT, 40000, payload, seq=2 + 8 * n, reply=True))
    capture = tmp_path / "flow.pcap"
    capture.write_bytes(samples.pcap(frames))
    return capture


def _run(
    parent: Path, child: Path, capture: Path, capsys: pytest.CaptureFixture[str]
) -> tuple[int, dict[str, Any]]:
    plugin = parent / "build" / "mmtp_zparent.so"
    return _cli(
        "-C",
        str(child),
        "run",
        str(capture),
        "--sdk",
        str(_sdk()),
        "--cc",
        _cc(),
        "--plugin",
        str(plugin),
        "--protocol",
        "ZPARENT",
        capsys=capsys,
    )


def _paths(doc: dict[str, Any]) -> dict[str, int]:
    return {p["path"].lower(): p["packets"] for p in doc["result"]["paths"]}


def test_a_child_that_sorts_first_loads_with_the_deferred_call(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    parent, child = _projects(tmp_path, capsys, claimed=True, registration=DEFERRED)
    code, doc = _run(parent, child, _capture(tmp_path), capsys)
    assert code == 0, (doc["error"], doc["diagnostics"])
    plugins = doc["result"]["plugins"]
    assert plugins.index("mmtp_achild.so") < plugins.index("mmtp_zparent.so"), plugins
    # Every data segment, from the first: the 3 handshake packets have no
    # payload.
    assert _paths(doc) == {
        "meta.ethernet.ip.tcp.zparent.achild": 6,
        "meta.ethernet.ip.tcp.unknown": 3,
    }
    child_protocol, parent_protocol = doc["result"]["protocols"]
    assert (child_protocol["name"], child_protocol["packets"]) == ("ACHILD", 6)
    assert (parent_protocol["name"], parent_protocol["packets"]) == ("ZPARENT", 6)


def test_without_the_deferred_call_the_child_does_not_load(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    parent, child = _projects(tmp_path, capsys, claimed=True, registration=IMMEDIATE)
    code, doc = _run(parent, child, _capture(tmp_path), capsys)
    assert code == 6
    assert doc["error"]["code"] == "test.load-failed"
    assert "init_extraction() failed" in doc["error"]["message"]


def test_without_process_claimed_layer_a_short_flow_has_no_child(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    parent, child = _projects(tmp_path, capsys, claimed=False, registration=DEFERRED)
    code, doc = _run(parent, child, _capture(tmp_path), capsys)
    assert code == 0, (doc["error"], doc["diagnostics"])
    # The child loaded (deferred), but TCP does not process the parent's layer
    # during the first 40 packets, so its children are never tried.
    assert _paths(doc) == {
        "meta.ethernet.ip.tcp.zparent": 6,
        "meta.ethernet.ip.tcp.unknown": 3,
    }
    child_protocol, parent_protocol = doc["result"]["protocols"]
    assert (child_protocol["name"], child_protocol["packets"]) == ("ACHILD", 0)
    assert (parent_protocol["name"], parent_protocol["packets"]) == ("ZPARENT", 6)
