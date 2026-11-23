"""Plot a routed .kicad_pcb as a layered copper map (PNG, no third-party deps).

Tracks are drawn per copper layer in distinct colours, pads in grey, vias as
white rings and the board outline as a light frame.  This is a review aid: it
shows what the router actually wrote, read back from the file rather than from
router state.

Usage:  python bench/plot_board.py <board.kicad_pcb> <out.png> [px_per_mm]
"""

from __future__ import annotations

import math
import re
import struct
import sys
import zlib

LAYER_STYLE = {
    "B.Cu": (60, 90, 220),
    "In2.Cu": (0, 190, 190),
    "In1.Cu": (235, 165, 40),
    "F.Cu": (215, 55, 55),
}
BG = (14, 18, 22)
PAD = (150, 150, 155)
EDGE = (235, 235, 235)
VIA_RING = (245, 245, 245)
VIA_HOLE = (25, 25, 28)


def png_write(path: str, w: int, h: int, rgb: bytearray) -> None:
    raw = bytearray()
    stride = w * 3
    for y in range(h):
        raw.append(0)
        raw += rgb[y * stride : (y + 1) * stride]

    def chunk(tag: bytes, data: bytes) -> bytes:
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    header = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n")
        f.write(chunk(b"IHDR", header))
        f.write(chunk(b"IDAT", zlib.compress(bytes(raw), 6)))
        f.write(chunk(b"IEND", b""))


def floats(text: str) -> list[float]:
    return [float(v) for v in text.split()]


def blocks(text: str, head: str):
    """Yield (start, end) of every balanced `(head ...)` node."""
    for m in re.finditer(r"\(" + re.escape(head) + r"\b", text):
        depth = 0
        i = m.start()
        in_str = False
        while i < len(text):
            c = text[i]
            if in_str:
                if c == "\\":
                    i += 1
                elif c == '"':
                    in_str = False
            elif c == '"':
                in_str = True
            elif c == "(":
                depth += 1
            elif c == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        yield m.start(), i + 1


def rot(x: float, y: float, deg: float) -> tuple[float, float]:
    if not deg:
        return x, y
    a = math.radians(deg)
    c, s = math.cos(a), math.sin(a)
    return x * c + y * s, -x * s + y * c


def main() -> int:
    board, out = sys.argv[1], sys.argv[2]
    scale = float(sys.argv[3]) if len(sys.argv) > 3 else 14.0
    src = open(board, encoding="utf-8").read()

    segs: list[tuple[str, float, float, float, float, float]] = []
    for m in re.finditer(r"\(segment\s+(.*?)\n\t\)", src, re.S):
        body = m.group(1)
        start = re.search(r"\(start ([-\d. ]+)\)", body)
        end = re.search(r"\(end ([-\d. ]+)\)", body)
        width = re.search(r"\(width ([\d.]+)\)", body)
        layer = re.search(r'\(layer "([^"]+)"\)', body)
        if not (start and end and width and layer):
            continue
        sx, sy = floats(start.group(1))
        ex, ey = floats(end.group(1))
        segs.append((layer.group(1), sx, sy, ex, ey, float(width.group(1))))

    vias: list[tuple[float, float, float]] = []
    for m in re.finditer(r"\(via\s+(.*?)\n\t\)", src, re.S):
        body = m.group(1)
        at = re.search(r"\(at ([-\d. ]+)\)", body)
        size = re.search(r"\(size ([\d.]+)\)", body)
        if at and size:
            vx, vy = floats(at.group(1))[:2]
            vias.append((vx, vy, float(size.group(1))))

    pads: list[tuple[float, float, float, float, float]] = []  # cx, cy, w, h, angle
    for bs, be in blocks(src, "footprint"):
        fp = src[bs:be]
        at = re.search(r"\(at ([-\d. ]+)\)", fp)
        if not at:
            continue
        vals = floats(at.group(1))
        fx, fy = vals[0], vals[1]
        fa = vals[2] if len(vals) > 2 else 0.0
        for ps, pe in blocks(fp, "pad"):
            pad = fp[ps:pe]
            pat = re.search(r"\(at ([-\d. ]+)\)", pad)
            psz = re.search(r"\(size ([\d. ]+)\)", pad)
            if not (pat and psz):
                continue
            pv = floats(pat.group(1))
            dx, dy = pv[0], pv[1]
            pa = pv[2] if len(pv) > 2 else 0.0
            sx, sy = rot(dx, dy, fa)
            sw, sh = floats(psz.group(1))[:2]
            pads.append((fx + sx, fy + sy, sw, sh, fa + pa))

    edges: list[tuple[float, float, float, float]] = []
    for m in re.finditer(r"\(gr_(?:line|rect)\s+(.*?)\n\t\)", src, re.S):
        body = m.group(1)
        if 'Edge.Cuts' not in body:
            continue
        start = re.search(r"\(start ([-\d. ]+)\)", body)
        end = re.search(r"\(end ([-\d. ]+)\)", body)
        if start and end:
            sx, sy = floats(start.group(1))[:2]
            ex, ey = floats(end.group(1))[:2]
            edges.append((sx, sy, ex, ey))
            if "gr_rect" in m.group(0)[:9]:
                edges.append((ex, sy, ex, ey))
                edges.append((sx, ey, ex, ey))

    xs = [s[1] for s in segs] + [s[3] for s in segs] + [v[0] for v in vias] + [p[0] for p in pads]
    ys = [s[2] for s in segs] + [s[4] for s in segs] + [v[1] for v in vias] + [p[1] for p in pads]
    if not xs:
        print("nothing to draw")
        return 1
    pad_mm = 1.5
    x0, x1 = min(xs) - pad_mm, max(xs) + pad_mm
    y0, y1 = min(ys) - pad_mm, max(ys) + pad_mm
    w = int(math.ceil((x1 - x0) * scale))
    h = int(math.ceil((y1 - y0) * scale))
    rgb = bytearray(BG * (w * h))

    def blend(px: int, py: int, colour, alpha: float) -> None:
        if px < 0 or py < 0 or px >= w or py >= h:
            return
        i = (py * w + px) * 3
        for k in range(3):
            rgb[i + k] = int(rgb[i + k] * (1.0 - alpha) + colour[k] * alpha)

    def draw_disc(cx, cy, r, colour, alpha) -> None:
        px0 = max(0, int((cx - r - x0) * scale))
        px1 = min(w - 1, int((cx + r - x0) * scale) + 1)
        py0 = max(0, int((cy - r - y0) * scale))
        py1 = min(h - 1, int((cy + r - y0) * scale) + 1)
        rr = r * scale
        for py in range(py0, py1 + 1):
            dy = (py + 0.5) / scale + y0 - cy
            for px in range(px0, px1 + 1):
                dx = (px + 0.5) / scale + x0 - cx
                if dx * dx + dy * dy <= rr * rr:
                    blend(px, py, colour, alpha)

    def draw_seg(sx, sy, ex, ey, width, colour, alpha) -> None:
        half = max(width * 0.5, 0.4 / scale)
        px0 = max(0, int((min(sx, ex) - half - x0) * scale))
        px1 = min(w - 1, int((max(sx, ex) + half - x0) * scale) + 1)
        py0 = max(0, int((min(sy, ey) - half - y0) * scale))
        py1 = min(h - 1, int((max(sy, ey) + half - y0) * scale) + 1)
        dx, dy = ex - sx, ey - sy
        l2 = dx * dx + dy * dy
        for py in range(py0, py1 + 1):
            wy = (py + 0.5) / scale + y0
            for px in range(px0, px1 + 1):
                wx = (px + 0.5) / scale + x0
                t = 0.0 if l2 == 0 else max(0.0, min(1.0, ((wx - sx) * dx + (wy - sy) * dy) / l2))
                qx, qy = sx + t * dx, sy + t * dy
                if (wx - qx) ** 2 + (wy - qy) ** 2 <= half * half:
                    blend(px, py, colour, alpha)

    def draw_rect(cx, cy, ww, hh, angle, colour, alpha) -> None:
        hx, hy = ww / 2, hh / 2
        corners = [rot(-hx, -hy, angle), rot(hx, -hy, angle),
                   rot(hx, hy, angle), rot(-hx, hy, angle)]
        corners = [(cx + a, cy + b) for a, b in corners]
        minx = min(c[0] for c in corners)
        maxx = max(c[0] for c in corners)
        miny = min(c[1] for c in corners)
        maxy = max(c[1] for c in corners)
        px0 = max(0, int((minx - x0) * scale))
        px1 = min(w - 1, int((maxx - x0) * scale) + 1)
        py0 = max(0, int((miny - y0) * scale))
        py1 = min(h - 1, int((maxy - y0) * scale) + 1)
        inv = rot(1, 0, -angle)
        for py in range(py0, py1 + 1):
            wy = (py + 0.5) / scale + y0 - cy
            for px in range(px0, px1 + 1):
                wx = (px + 0.5) / scale + x0 - cx
                lx, ly = wx * inv[0] + wy * inv[1], -wx * inv[1] + wy * inv[0]
                if abs(lx) <= hx and abs(ly) <= hy:
                    blend(px, py, colour, alpha)

    for layer, *rest in sorted(segs, key=lambda s: s[0]):
        draw_seg(*rest, LAYER_STYLE.get(layer, (150, 150, 150)), 0.85)
    for cx, cy, pw, ph, ang in pads:
        draw_rect(cx, cy, pw, ph, ang, PAD, 0.75)
    for vx, vy, size in vias:
        draw_disc(vx, vy, size / 2, VIA_RING, 0.95)
        draw_disc(vx, vy, size / 4, VIA_HOLE, 0.9)
    for ex0, ey0, ex1, ey1 in edges:
        draw_seg(ex0, ey0, ex1, ey1, 0.15, EDGE, 0.8)

    png_write(out, w, h, rgb)
    by_layer: dict[str, int] = {}
    for layer, *_ in segs:
        by_layer[layer] = by_layer.get(layer, 0) + 1
    print(f"{out}: {w}x{h}px, {len(segs)} segments {by_layer}, "
          f"{len(vias)} vias, {len(pads)} pads")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
