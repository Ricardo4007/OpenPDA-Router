"""Repair the layers the EAGLE import could not map.

`kicad-cli pcb import --format eagle` succeeds but leaves some nodes on
`(layer "UNDEFINED")`, and pcbnew then refuses to load the whole board.  Almost
all of them are *property text* inside otherwise valid footprints (EAGLE's
`tNames`/`bNames` layers), so dropping the parent would delete real components.
This rewrites those to F.SilkS, and drops only top-level `zone` nodes whose layer
genuinely failed to map.

Usage: uno_fix_layers.py IN.kicad_pcb OUT.kicad_pcb
"""
from __future__ import annotations

import sys
from collections import Counter
from pathlib import Path

UNDEF = '(layer "UNDEFINED")'


def top_nodes(text: str):
    """Yield (start, end, head) for every depth-1 node of the kicad_pcb root."""
    depth = 0
    start = -1
    for k, c in enumerate(text):
        if c == "(":
            depth += 1
            if depth == 2:
                start = k
        elif c == ")":
            if depth == 2 and start >= 0:
                head = text[start + 1 : start + 24].split(None, 1)[0].strip()
                yield start, k + 1, head
                start = -1
            depth -= 1
            if depth == 0:
                return


def main() -> int:
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    text = src.read_text(encoding="utf-8")
    dropped: Counter[str] = Counter()
    rewritten = 0
    pieces: list[str] = []
    last = 0
    for start, end, head in list(top_nodes(text)):
        node = text[start:end]
        if UNDEF not in node:
            continue
        if head == "zone":
            dropped[head] += 1
            pieces.append(text[last:start])
            last = end
            continue
        fixed = node.replace(UNDEF, '(layer "F.SilkS")')
        rewritten += node.count(UNDEF)
        pieces.append(text[last:start])
        pieces.append(fixed)
        last = end
    pieces.append(text[last:])
    out = "".join(pieces)
    dst.write_text(out, encoding="utf-8")
    print(f"rewrote {rewritten} undefined layer refs, dropped {dict(dropped)}")
    print("remaining UNDEFINED refs:", out.count(UNDEF))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
