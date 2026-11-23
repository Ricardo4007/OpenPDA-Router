"""Make any native KiCad board usable as a router test bench.

1. load it, translate so the Edge.Cuts bounding box starts at (0, 0),
2. replace the outline with that bounding rectangle (the only outline shape the
   router models), and save `<stem>_routed.kicad_pcb` — the reference routing,
3. write `<stem>_bare.text.kicad_pcb` with every track and via removed,
4. write `<stem>_bare.kicad_pcb` with `custom` pads downgraded to rect, because
   the router does not parse custom primitives.

Usage: bench_prepare.py BOARD.kicad_pcb OUT/stem
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

import pcbnew  # type: ignore[import-not-found]

CUSTOM = re.compile(r'(\(pad "[^"]*"\s+\S+\s+)custom\b')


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


def strip(text: str) -> tuple[str, dict[str, int]]:
    removed: dict[str, int] = {}
    pieces: list[str] = []
    last = 0
    for start, end, head in list(top_nodes(text)):
        if head in ("segment", "via", "arc"):
            removed[head] = removed.get(head, 0) + 1
            pieces.append(text[last:start])
            last = end
    pieces.append(text[last:])
    return "".join(pieces), removed


def main() -> int:
    src, stem = Path(sys.argv[1]), Path(sys.argv[2])
    stem.parent.mkdir(parents=True, exist_ok=True)

    board = pcbnew.LoadBoard(str(src))
    if board is None:
        raise SystemExit(f"cannot load {src}")

    xs: list[int] = []
    ys: list[int] = []
    for d in board.GetDrawings():
        if d.GetLayer() != pcbnew.Edge_Cuts:
            continue
        box = d.GetBoundingBox()
        xs += [box.GetLeft(), box.GetRight()]
        ys += [box.GetTop(), box.GetBottom()]
    if not xs:
        raise SystemExit("no Edge.Cuts geometry")
    shift = pcbnew.VECTOR2I(-min(xs), -min(ys))
    for item in list(board.GetFootprints()) + list(board.GetTracks()) + list(board.GetDrawings()):
        item.Move(shift)
    for zone in board.Zones():
        zone.Move(shift)
    w, h = max(xs) - min(xs), max(ys) - min(ys)
    for d in list(board.GetDrawings()):
        if d.GetLayer() == pcbnew.Edge_Cuts:
            board.Remove(d)
    corners = [(0, 0), (w, 0), (w, h), (0, h)]
    for k in range(4):
        seg = pcbnew.PCB_SHAPE(board)
        seg.SetShape(pcbnew.SHAPE_T_SEGMENT)
        seg.SetLayer(pcbnew.Edge_Cuts)
        seg.SetWidth(int(pcbnew.FromMM(0.05)))
        seg.SetStart(pcbnew.VECTOR2I(int(corners[k][0]), int(corners[k][1])))
        seg.SetEnd(pcbnew.VECTOR2I(int(corners[(k + 1) % 4][0]), int(corners[(k + 1) % 4][1])))
        board.Add(seg)
    board.BuildConnectivity()

    routed = Path(f"{stem}_routed.kicad_pcb")
    pcbnew.SaveBoard(str(routed), board)
    print(f"wrote {routed}  {pcbnew.ToMM(w):.1f} x {pcbnew.ToMM(h):.1f} mm  "
          f"footprints={len(board.GetFootprints())}")

    text = routed.read_text(encoding="utf-8")
    bare, removed = strip(text)
    bare_file = Path(f"{stem}_bare.text.kicad_pcb")
    bare_file.write_text(bare, encoding="utf-8")
    print(f"wrote {bare_file}  removed={removed}")

    out, n = CUSTOM.subn(r"\1rect", bare)
    final = Path(f"{stem}_bare.kicad_pcb")
    final.write_text(out, encoding="utf-8")
    print(f"wrote {final}  custom pads downgraded={n}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
