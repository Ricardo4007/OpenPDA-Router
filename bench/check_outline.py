"""Outline / track containment check that reads whole `gr_line` blocks.

The earlier version filtered on the matched substring, which never contains the
`(layer "Edge.Cuts")` child, so it reported "no outline" on real boards.
"""

from __future__ import annotations

import re
import sys

from plot_board import blocks, floats


def main() -> int:
    for path in sys.argv[1:]:
        s = open(path, encoding="utf-8").read()
        pts: list[tuple[float, float]] = []
        for bs, be in blocks(s, "gr_line"):
            body = s[bs:be]
            if "Edge.Cuts" not in body:
                continue
            st = re.search(r"\(start ([-\d. ]+)\)", body)
            en = re.search(r"\(end ([-\d. ]+)\)", body)
            if st and en:
                pts.append(tuple(floats(st.group(1))[:2]))
                pts.append(tuple(floats(en.group(1))[:2]))
        if not pts:
            print(f"{path}: no Edge.Cuts lines")
            continue
        x0 = min(p[0] for p in pts)
        x1 = max(p[0] for p in pts)
        y0 = min(p[1] for p in pts)
        y1 = max(p[1] for p in pts)

        outside = []
        n = 0
        for bs, be in blocks(s, "segment"):
            body = s[bs:be]
            st = re.search(r"\(start ([-\d. ]+)\)", body)
            en = re.search(r"\(end ([-\d. ]+)\)", body)
            if not (st and en):
                continue
            n += 1
            for raw in (st.group(1), en.group(1)):
                px, py = floats(raw)[:2]
                if not (x0 - 1e-6 <= px <= x1 + 1e-6 and y0 - 1e-6 <= py <= y1 + 1e-6):
                    outside.append((px, py))
                    break
        print(f"{path}: board ({x0:.3f},{y0:.3f})-({x1:.3f},{y1:.3f}); "
              f"{n} segments; {len(outside)} start/end outside the outline")
        for p in outside[:5]:
            print(f"    outside: ({p[0]:.3f}, {p[1]:.3f})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
