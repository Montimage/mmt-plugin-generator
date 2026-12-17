#!/usr/bin/env python3
"""Field-by-field differential check of one evaluation against tshark.

Usage: check_tshark_fields.py CAPTURE EVAL_DIR [--port N]

EVAL_DIR is a pcap_eval.py --out directory; its frames.jsonl is what the
plugin reported. tshark (on PATH) decodes CAPTURE as Kafka on the
evaluation port (--decode-as tcp.port==N,kafka). The check fails when:

- any frame on the evaluation port is malformed to tshark,
- tshark decodes a Kafka frame the plugin's dump does not carry,
- or a compared field differs: a request's api_key, api_version,
  correlation_id, client_id, declared frame length and complete topic
  list (all occurrences of kafka.topic_name, not just the first), a
  response's api_key, correlation_id, declared frame length and first
  error code.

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


def malformed_frames(capture: Path, port: int) -> list[str]:
    out = run_tshark(
        capture,
        port,
        ["-Y", f"_ws.malformed && tcp.port == {port}", "-T", "fields", "-e", "frame.number"],
    )
    return [line.strip() for line in out.splitlines() if line.strip()]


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
    args = parser.parse_args()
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
    reference = tshark_kafka(args.capture, args.port)

    problems = [
        f"frame {n}: malformed to tshark" for n in malformed_frames(args.capture, args.port)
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
    print(f"PASS: {len(reference)} Kafka frames agree with tshark field by field")
    return 0


if __name__ == "__main__":
    sys.exit(main())
