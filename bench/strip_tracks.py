#!/usr/bin/env python3
"""Delete every track and via from a .kicad_pcb, optionally move the board to (0,0).

The board is text; this only removes top-level `(segment ...)` and `(via ...)`
groups, so everything else stays byte-identical (the router's writer relies on
that).  Works for KiCad 5 through 10 because the group names are stable.

`--origin auto` subtracts the top-left corner of the Edge.Cuts bounding box from
all absolute coordinates (board graphics, module origins, zone points).  The
router's raster starts at (0,0); real boards rarely do.  Footprint-internal
coordinates are relative and are left alone.

Usage:
  python bench/strip_tracks.py --board IN.kicad_pcb --output OUT.kicad_pcb \
      [--origin auto]
"""

from __future__ import annotations

import argparse
import re
from pathlib import Path

COORD = r"[+-]?\d+(?:\.\d+)?"
PAIR = re.compile(r"(\((?:start|end|at|mid|center|xy)\s+)(" + COORD + r")\s+(" + COORD + r")")
AT = re.compile(r"(\(at\s+)(" + COORD + r")\s+(" + COORD + r")")


def top_level_spans(text: str) -> list[tuple[int, int, str]]:
    root = text.find("(")
    if root < 0:
        raise SystemExit("not a kicad_pcb: no '(' found")
    spans: list[tuple[int, int, str]] = []
    depth = 0
    start = -1
    in_string = False
    escape = False
    for i in range(root, len(text)):
        ch = text[i]
        if in_string:
            if escape:
                escape = False
            elif ch == "\\":
                escape = True
            elif ch == '"':
                in_string = False
            continue
        if ch == '"':
            in_string = True
            continue
        if ch == "(":
            depth += 1
            if depth == 2:
                start = i
            continue
        if ch == ")":
            if depth == 2 and start >= 0:
                word = text[start + 1: start + 30].split(None, 1)[0].split(")")[0].strip()
                spans.append((start, i + 1, word))
                start = -1
            depth -= 1
            if depth == 0:
                break
    return spans


def fmt(v: float) -> str:
    s = f"{v:.6f}".rstrip("0").rstrip(".")
    return "0" if s in {"-0", ""} else s


def shift_pairs(block: str, dx: float, dy: float) -> str:
    def repl(m: re.Match[str]) -> str:
        return f"{m.group(1)}{fmt(float(m.group(2)) - dx)} {fmt(float(m.group(3)) - dy)}"
    return PAIR.sub(repl, block)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", required=True)
    ap.add_argument("--output", required=True)
    ap.add_argument("--origin", default="", choices=["", "auto"])
    args = ap.parse_args()

    text = Path(args.board).read_text(encoding="utf-8", errors="surrogateescape")
    spans = top_level_spans(text)
    drop = [(s, e) for (s, e, head) in spans if head in {"segment", "via", "arc"}]
    print(f"top-level groups: {len(spans)}, removing {len(drop)} (segments/vias)")

    dx = dy = 0.0
    if args.origin == "auto":
        xs: list[float] = []
        ys: list[float] = []
        for s, e, head in spans:
            block = text[s:e]
            if "Edge.Cuts" not in block:
                continue
            for m in PAIR.finditer(block):
                xs.append(float(m.group(2)))
                ys.append(float(m.group(3)))
        if not xs:
            raise SystemExit("no Edge.Cuts coordinates found")
        dx, dy = min(xs), min(ys)
        print(f"origin: ({dx}, {dy}) mm subtracted")

    # Rebuild from the end so the spans stay valid.
    for s, e, head in sorted(spans, key=lambda x: x[0], reverse=True):
        block = text[s:e]
        if head in {"segment", "via"}:
            # take the following newline/indentation with it
            end = e
            while end < len(text) and text[end] in " \t":
                end += 1
            if end < len(text) and text[end] in "\r\n":
                end += 1
            text = text[:s] + text[end:]
            continue
        if args.origin == "":
            continue
        if head.startswith("gr_"):
            new = shift_pairs(block, dx, dy)
        elif head in {"module", "footprint"}:
            # Only the module origin is absolute; pad/text coordinates are local.
            new = AT.sub(lambda m: f"{m.group(1)}{fmt(float(m.group(2)) - dx)} "
                                   f"{fmt(float(m.group(3)) - dy)}", block, count=1)
        elif head == "zone":
            new = shift_pairs(block, dx, dy)
        else:
            continue
        if new != block:
            text = text[:s] + new + text[e:]

    text = re.sub(r"\(tracks\s+\d+\)", "(tracks 0)", text, count=1)
    Path(args.output).parent.mkdir(parents=True, exist_ok=True)
    Path(args.output).write_text(text, encoding="utf-8", errors="surrogateescape")
    print("wrote", args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
