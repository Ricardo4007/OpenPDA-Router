#!/usr/bin/env python3
"""List nets, pad counts and references from a .kicad_pcb (text only).

Used to choose a routing order from the board's purpose, not from net ids.
Handles both the KiCad 5 form `(net 5 GND)` and the later `(net 5 "GND")`.

Usage:
  python bench/board_nets.py --board B.kicad_pcb [--top 50]
"""

from __future__ import annotations

import argparse
import collections
import re
from pathlib import Path


def span(text: str, start: int) -> int:
    """End index (exclusive) of the balanced group starting at `start`."""
    depth = 0
    in_string = False
    escape = False
    for i in range(start, len(text)):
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
        elif ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
            if depth == 0:
                return i + 1
    return len(text)


def groups(text: str, head: str) -> list[str]:
    out: list[str] = []
    i = 0
    token = "(" + head + " "
    while True:
        i = text.find(token, i)
        if i < 0:
            return out
        j = span(text, i)
        out.append(text[i:j])
        i = j


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", required=True)
    ap.add_argument("--top", type=int, default=60)
    ap.add_argument("--width", type=int, default=26)
    args = ap.parse_args()

    text = Path(args.board).read_text(encoding="utf-8", errors="surrogateescape")
    per_net = collections.Counter()
    refs = collections.defaultdict(set)
    smd = collections.Counter()
    thru = collections.Counter()
    net_re = re.compile(r"\(net\s+\d+\s+(?:\"([^\"]*)\"|([^\s\)]+))\)")
    ref_re = re.compile(r"\(fp_text\s+reference\s+([^\s\)]+)")

    mods = groups(text, "module") + groups(text, "footprint")
    for mod in mods:
        m = ref_re.search(mod)
        ref = m.group(1) if m else "?"
        for pad in groups(mod, "pad"):
            nm = net_re.search(pad)
            if not nm:
                continue
            net = nm.group(1) if nm.group(1) is not None else nm.group(2)
            if not net:
                continue
            per_net[net] += 1
            refs[net].add(ref)
            if " smd " in pad[:80]:
                smd[net] += 1
            else:
                thru[net] += 1

    print(f"footprints: {len(mods)}, nets with pads: {len(per_net)}, "
          f"pads: {sum(per_net.values())}")
    print(f"{'pads':>4}  {'smd':>3} {'thru':>4}  net / refs")
    for net, n in per_net.most_common(args.top):
        r = ",".join(sorted(refs[net])[:10])
        more = "" if len(refs[net]) <= 10 else f",+{len(refs[net]) - 10}"
        print(f"{n:4d}  {smd[net]:3d} {thru[net]:4d}  {net:{args.width}s} {r}{more}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
