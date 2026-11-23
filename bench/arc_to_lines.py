"""Convert Edge.Cuts `gr_arc` nodes into short `gr_line` chains.

The native router's board-edge reader accepts only `gr_line`, `gr_rect` and
`gr_poly` (see `src/kicad.cpp`).  Official boards do have arcs on
Edge.Cuts, so this approximates each arc with a polyline fine enough for a
0.05 mm grid (1 degree per segment is ~0.5 um on a 30 mm radius).

Usage: arc_to_lines.py IN.kicad_pcb OUT.kicad_pcb [--segments N]
"""
from __future__ import annotations

import math
import sys
from pathlib import Path


def top_nodes(text: str):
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


def get(node: str, key: str) -> tuple[float, float] | None:
    i = node.find(f"({key} ")
    if i < 0:
        return None
    j = node.find(")", i)
    parts = node[i + len(key) + 2 : j].split()
    if len(parts) < 2:
        return None
    return float(parts[0]), float(parts[1])


def arc_points(start, mid, end, segments: int):
    ax, ay = start
    bx, by = mid
    cx, cy = end
    d = 2 * (ax * (by - cy) + bx * (cy - ay) + cx * (ay - by))
    if abs(d) < 1e-12:
        return [start, end]
    ux = ((ax * ax + ay * ay) * (by - cy) + (bx * bx + by * by) * (cy - ay)
          + (cx * cx + cy * cy) * (ay - by)) / d
    uy = ((ax * ax + ay * ay) * (cx - bx) + (bx * bx + by * by) * (ax - cx)
          + (cx * cx + cy * cy) * (bx - ax)) / d
    r = math.hypot(ax - ux, ay - uy)
    a0 = math.atan2(ay - uy, ax - ux)
    a1 = math.atan2(by - uy, bx - ux)
    a2 = math.atan2(cy - uy, cx - ux)

    def norm(a):
        while a < 0:
            a += 2 * math.pi
        return a

    # Sweep from a0 to a2 in the direction that passes through the mid angle.
    def sweep(a, b, through):
        d1 = (b - a) % (2 * math.pi)
        d2 = (through - a) % (2 * math.pi)
        return d1 if d2 <= d1 else d1 - 2 * math.pi

    total = sweep(a0, a2, a1)
    pts = []
    for k in range(segments + 1):
        ang = a0 + total * k / segments
        pts.append((ux + r * math.cos(ang), uy + r * math.sin(ang)))
    return pts


def main() -> int:
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    segments = 24
    if "--segments" in sys.argv:
        segments = int(sys.argv[sys.argv.index("--segments") + 1])

    text = src.read_text(encoding="utf-8")
    pieces: list[str] = []
    last = 0
    converted = 0
    for start, end, head in list(top_nodes(text)):
        node = text[start:end]
        if head != "gr_arc" or "Edge.Cuts" not in node:
            continue
        s = get(node, "start")
        m = get(node, "mid")
        e = get(node, "end")
        if not (s and m and e):
            continue
        pts = arc_points(s, m, e, segments)
        width = get(node, "width")
        stroke = f"(stroke (width {width[0]}) (type solid))" if width else \
                 "(stroke (width 0.05) (type solid))"
        lines = []
        for k in range(len(pts) - 1):
            (x0, y0), (x1, y1) = pts[k], pts[k + 1]
            lines.append(
                f'\t(gr_line\n\t\t(start {x0:.6f} {y0:.6f})\n\t\t(end {x1:.6f} {y1:.6f})\n'
                f"\t\t{stroke}\n\t\t(layer \"Edge.Cuts\")\n\t\t(uuid \"{converted:08x}-0000-4000-8000-{k:012x}\")\n\t)\n"
            )
        pieces.append(text[last:start])
        pieces.append("".join(lines))
        last = end
        converted += 1
    pieces.append(text[last:])
    dst.write_text("".join(pieces), encoding="utf-8")
    print(f"converted {converted} Edge.Cuts arc(s) into polylines of {segments} segments")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
