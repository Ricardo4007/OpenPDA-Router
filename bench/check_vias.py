"""Check vias (and optionally tracks) for positions outside the Edge.Cuts box."""

from __future__ import annotations

import re
import sys

from plot_board import blocks, floats


def outline(s: str) -> tuple[float, float, float, float] | None:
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
        return None
    return (min(p[0] for p in pts), min(p[1] for p in pts),
            max(p[0] for p in pts), max(p[1] for p in pts))


def main() -> int:
    for path in sys.argv[1:]:
        s = open(path, encoding="utf-8").read()
        box = outline(s)
        if box is None:
            print(f"{path}: no outline")
            continue
        x0, y0, x1, y1 = box
        bad_vias = []
        n_vias = 0
        for bs, be in blocks(s, "via"):
            body = s[bs:be]
            at = re.search(r"\(at ([-\d. ]+)\)", body)
            if not at:
                continue
            n_vias += 1
            vx, vy = floats(at.group(1))[:2]
            if not (x0 - 1e-6 <= vx <= x1 + 1e-6 and y0 - 1e-6 <= vy <= y1 + 1e-6):
                bad_vias.append((vx, vy))
        bad_segs = 0
        for bs, be in blocks(s, "segment"):
            body = s[bs:be]
            for tag in ("start", "end"):
                m = re.search(r"\(" + tag + r" ([-\d. ]+)\)", body)
                if not m:
                    continue
                px, py = floats(m.group(1))[:2]
                if not (x0 - 1e-6 <= px <= x1 + 1e-6 and y0 - 1e-6 <= py <= y1 + 1e-6):
                    bad_segs += 1
                    break
        print(f"{path}: box ({x0:.2f},{y0:.2f})-({x1:.2f},{y1:.2f}); "
              f"{n_vias} vias, {len(bad_vias)} outside; {bad_segs} segments outside")
        for p in bad_vias[:6]:
            print(f"    via outside: ({p[0]:.2f}, {p[1]:.2f})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
