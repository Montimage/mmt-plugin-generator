#!/usr/bin/env python3
"""Field-by-field differential check of one evaluation against tshark.

Usage: check_tshark_fields.py CAPTURE EVAL_DIR [--port N]
       [--supported-keys 0,1,...]

EVAL_DIR is a pcap_eval.py --out directory; its frames.jsonl is what the
plugin reported. tshark (on PATH) decodes CAPTURE as Kafka on the
evaluation port (--decode-as tcp.port==N,kafka). The check fails when:

- a frame in scope is malformed to tshark,
- tshark decodes an in-scope Kafka frame the plugin's dump does not carry,
- or a compared field differs: a request's api_key, api_version,
  correlation_id, client_id, declared frame length and complete topic
  list (all occurrences of kafka.topic_name, not just the first), a
  response's api_key, correlation_id, declared frame length and first
  error code.

With ``--supported-keys``, a frame whose first kafka.api_key occurrence is
another api key is outside the plugin's supported scope and is not
field-compared. A frame with no api key stays in scope (nothing proves it
unsupported). A malformed frame fails unless every api key present on it is
outside the supported set; a malformed frame without a visible key fails
too, because it cannot be proved out of scope.

The plugin's scalar values are the first frame that ends in the segment,
so each is compared with tshark's first occurrence; topic names are
multi-valued, so the whole occurrence list is compared (the plugin keeps
at most three names).

``--tolerate ATTR=FRAMES`` records a documented tshark gap: on the listed
comma-separated frame numbers the attribute is not compared (tshark 4.6.9
does not correlate a Produce v11 response with its request, so it has no
api_key or error for it).

Exit codes: 0 the fields agree, 1 a difference, 2 usage, 3 tshark is not
on PATH or rejects the capture.
"""

from __future__ import annotations

import argparse
import json
import shutil
import subprocess
import sys
from pathlib import Path

TOPICS_KEPT = 3  # the plugin's KF_TOPICS_KEPT


def run_tshark(capture: Path, port: int, extra: list[str]) -> str:
    cmd = [
        "tshark",
        "-n",
        "-r",
        str(capture),
        "-d",
        f"tcp.port=={port},kafka",
        *extra,
    ]
    done = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if done.returncode != 0:
        print(f"check_tshark_fields: tshark failed: {done.stderr.strip()}", file=sys.stderr)
        sys.exit(3)
    return done.stdout


def occurrences(cell: str) -> list[str]:
    return [v for v in cell.split(",") if v != ""]


def tshark_kafka(capture: Path, port: int) -> dict[int, dict[str, list[str]]]:
    fields = (
        "api_key",
        "api_version",
        "correlation_id",
        "client_id",
        "len",
        "topic_name",
        "error",
    )
    cmd = ["-Y", "kafka", "-T", "fields", "-E", "occurrence=a", "-e", "frame.number"]
    cmd += [arg for f in fields for arg in ("-e", f"kafka.{f}")]
    rows: dict[int, dict[str, list[str]]] = {}
    for line in run_tshark(capture, port, cmd).splitlines():
        cells = line.split("\t")
        rows[int(cells[0])] = {
            name: occurrences(cell) for name, cell in zip(fields, cells[1:], strict=False)
        }
    return rows


def key_values(cell: str) -> list[int]:
    keys: list[int] = []
    for value in occurrences(cell):
        try:
            keys.append(int(value, 0))
        except ValueError:
            pass
    return keys


def in_scope(row: dict[str, list[str]], supported_keys: set[int] | None) -> bool:
    """Whether a decoded Kafka frame is in the plugin's supported scope.

    The first api-key occurrence decides, because the plugin's scalar values
    are for the first frame it reports. A missing or unparsable key stays in
    scope: only a visible unsupported key proves the frame is outside it.
    """
    if supported_keys is None:
        return True
    values = row.get("api_key", [])
    if not values:
        return True
    try:
        return int(values[0], 0) in supported_keys
    except ValueError:
        return True


def malformed_frames(capture: Path, port: int, supported_keys: set[int] | None) -> list[str]:
    out = run_tshark(
        capture,
        port,
        [
            "-Y",
            f"_ws.malformed && tcp.port == {port}",
            "-T",
            "fields",
            "-E",
            "occurrence=a",
            "-e",
            "frame.number",
            "-e",
            "kafka.api_key",
        ],
    )
    frames: list[str] = []
    for line in out.splitlines():
        cells = line.split("\t")
        if not cells or not cells[0].strip():
            continue
        keys = key_values(cells[1] if len(cells) > 1 else "")
        if (
            supported_keys is not None
            and keys
            and all(key not in supported_keys for key in keys)
        ):
            continue  # visibly only unsupported-api traffic: outside scope
        frames.append(cells[0].strip())
    return frames


def first(row: dict[str, list[str]], name: str) -> str | None:
    values = row.get(name, [])
    return values[0] if values else None


def compare(
    problems: list[str], frame: int, attr: str, plugin: str | None, tshark: str | None
) -> None:
    if tshark is None:
        if plugin is not None:
            problems.append(f"frame {frame}: {attr} plugin={plugin!r} but tshark has none")
    elif plugin is None or plugin != tshark:
        problems.append(f"frame {frame}: {attr} plugin={plugin!r} tshark={tshark!r}")


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("capture", type=Path)
    parser.add_argument("eval_dir", type=Path)
    parser.add_argument("--port", type=int, default=29092)
    parser.add_argument(
        "--tolerate",
        action="append",
        default=[],
        metavar="ATTR=FRAMES",
        help="do not compare ATTR on the comma-separated frame numbers "
        "(a documented tshark gap, e.g. api_key=15)",
    )
    parser.add_argument(
        "--supported-keys",
        metavar="KEYS",
        help="comma-separated api keys in the plugin's supported scope; "
        "frames whose first kafka.api_key is another key are not compared",
    )
    args = parser.parse_args()
    supported_keys: set[int] | None = None
    if args.supported_keys is not None:
        try:
            supported_keys = {
                int(item.strip(), 0) for item in args.supported_keys.split(",") if item.strip()
            }
        except ValueError:
            print(
                f"check_tshark_fields: bad --supported-keys {args.supported_keys!r}",
                file=sys.stderr,
            )
            return 2
        if not supported_keys:
            print("check_tshark_fields: --supported-keys is empty", file=sys.stderr)
            return 2
    tolerated: dict[str, set[int]] = {}
    for item in args.tolerate:
        attr, _, frames = item.partition("=")
        if not attr or not frames:
            print(f"check_tshark_fields: bad --tolerate {item!r}", file=sys.stderr)
            return 2
        tolerated.setdefault(attr, set()).update(int(f) for f in frames.split(","))

    if shutil.which("tshark") is None:
        print("check_tshark_fields: tshark is not on PATH", file=sys.stderr)
        return 3
    dump = args.eval_dir / "frames.jsonl"
    if not dump.is_file():
        print(f"check_tshark_fields: {dump} missing", file=sys.stderr)
        return 2
    plugin = {
        row["frame"]: row["attributes"]
        for row in (json.loads(line) for line in dump.read_text("utf-8").splitlines())
    }
    decoded = tshark_kafka(args.capture, args.port)
    reference = {
        frame: row for frame, row in decoded.items() if in_scope(row, supported_keys)
    }
    skipped = len(decoded) - len(reference)

    problems = [
        f"frame {n}: malformed to tshark"
        for n in malformed_frames(args.capture, args.port, supported_keys)
    ]
    for frame, trow in sorted(reference.items()):
        attrs = plugin.get(frame)
        if attrs is None:
            problems.append(f"frame {frame}: tshark decodes Kafka, the plugin reported nothing")
            continue
        attrs = dict(attrs)
        for attr, frames in tolerated.items():
            if frame in frames:
                attrs.pop(attr, None)
                trow[attr] = []
        kind = attrs.get("frame_type")
        compare(problems, frame, "api_key", attrs.get("api_key"), first(trow, "api_key"))
        compare(
            problems,
            frame,
            "correlation_id",
            attrs.get("correlation_id"),
            first(trow, "correlation_id"),
        )
        compare(problems, frame, "frame_length", attrs.get("frame_length"), first(trow, "len"))
        if kind == "request":
            compare(
                problems,
                frame,
                "api_version",
                attrs.get("api_version"),
                first(trow, "api_version"),
            )
            compare(problems, frame, "client_id", attrs.get("client_id"), first(trow, "client_id"))
            topics = trow.get("topic_name", [])
            if topics:
                shown = topics[:TOPICS_KEPT]
                compare(problems, frame, "topics", attrs.get("topics"), ",".join(shown))
                if len(topics) > TOPICS_KEPT:
                    print(
                        f"note: frame {frame} has {len(topics)} topics; "
                        f"the plugin reports the first {TOPICS_KEPT} only"
                    )
        elif kind == "response":
            compare(problems, frame, "error_code", attrs.get("error_code"), first(trow, "error"))
        else:
            problems.append(f"frame {frame}: no frame_type in the plugin's dump")

    if problems:
        for p in problems:
            print(f"DIFF: {p}", file=sys.stderr)
        return 1
    outside = f", {skipped} unsupported-api frames outside scope" if skipped else ""
    print(f"PASS: {len(reference)} Kafka frames agree with tshark field by field{outside}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
