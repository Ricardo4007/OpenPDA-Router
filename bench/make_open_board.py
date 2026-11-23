"""Build a ~N-open board from a routed board by removing whole nets' tracks.

The FreeRouting step-0 board is not in the repo (the .ses is gitignored), so the
closest reproducible equivalent is the final board with some nets' copper
stripped: each net that loses its tracks splits into one cluster per pad, which
raises the open count by (pads - 1).

Usage: make_open_board.py IN.kicad_pcb OUT.kicad_pcb --target 19
"""

from __future__ import annotations

import argparse
import re
import sys
from collections import Counter
from pathlib import Path

PAD = re.compile(r'\(pad\s+"[^"]*"')
NET = re.compile(r'\(net\s+"([^"]*)"\)')


def nodes(text: str, head: str):
    """Yield (begin, end, body) for every top-level node starting with `head`."""
    i = 0
    while True:
        j = text.find(head, i)
        if j < 0:
            return
        depth, k = 0, j
        while True:
            c = text[k]
            if c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    k += 1
                    break
            k += 1
        yield j, k, text[j:k]
        i = k


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("src", type=Path)
    ap.add_argument("dst", type=Path)
    ap.add_argument("--target", type=int, default=19)
    ap.add_argument("--already-open", type=int, default=7)
    args = ap.parse_args()

    text = args.src.read_text(encoding="utf-8")

    pads: Counter[str] = Counter()
    for _, _, body in nodes(text, "(pad"):
        m = NET.search(body)
        if m and m.group(1):
            pads[m.group(1)] += 1

    segs_by_net: Counter[str] = Counter()
    for _, _, body in nodes(text, "(segment"):
        m = NET.search(body)
        if m:
            segs_by_net[m.group(1)] += 1

    # Routing a net into one cluster is worth (pads - 1) connections; strip the
    # nets that give the closest total to the target without touching GND.
    need = max(args.target - args.already_open, 0)
    candidates = sorted(
        ((n, c) for n, c in segs_by_net.items() if n and n != "GND" and pads[n] >= 2),
        key=lambda kv: (abs((pads[kv[0]] - 1) - need), -kv[1]),
    )
    chosen: list[str] = []
    added = 0
    for name, _ in candidates:
        if added >= need:
            break
        chosen.append(name)
        added += max(pads[name] - 1, 1)

    print(f"stripping {len(chosen)} net(s), expected +{added} open "
          f"(target {args.target}, currently {args.already_open}):")
    for n in chosen:
        print(f"  {n}: {pads[n]} pads, {segs_by_net[n]} segments")

    out, i = [], 0
    for begin, end, body in nodes(text, "(segment"):
        m = NET.search(body)
        if m and m.group(1) in chosen:
            out.append(text[i:begin])
            i = end
            # swallow the trailing newline so the file stays tidy
            while i < len(text) and text[i] in "\r\n":
                i += 1
            continue
        out.append(text[i:begin])
        out.append(body)
        i = end
    out.append(text[i:])
    args.dst.write_text("".join(out), encoding="utf-8")
    print(f"wrote {args.dst}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
