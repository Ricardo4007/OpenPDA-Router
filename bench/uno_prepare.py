"""Turn the official Arduino UNO Rev3 board into a routing test bench.

Input is the KiCad import of Arduino's `UNO-TH_Rev3e.brd`.  Two outputs:

* `<out>_routed.kicad_pcb` — the same board translated so the Edge.Cuts bounding
  box starts at (0, 0).  This is the reference routing.
* `<out>_bare.kicad_pcb`   — the same board with every track and via removed,
  keeping the outline, the footprints (placement) and the copper zones.  This is
  the starting point for the router: the same netlist, the same placement, the
  same outline, nothing pre-routed.

Usage:
    python uno_prepare.py UNO-TH_Rev3e.kicad_pcb out/uno
"""
from __future__ import annotations

import sys
from pathlib import Path

import pcbnew  # type: ignore[import-not-found]


def cut_bbox(board: pcbnew.BOARD) -> tuple[int, int, int, int]:
    xs: list[int] = []
    ys: list[int] = []
    for d in board.GetDrawings():
        if d.GetLayer() != pcbnew.Edge_Cuts:
            continue
        box = d.GetBoundingBox()
        xs += [box.GetLeft(), box.GetRight()]
        ys += [box.GetTop(), box.GetBottom()]
    if not xs:
        raise SystemExit("no Edge.Cuts geometry found")
    return min(xs), min(ys), max(xs), max(ys)


def main() -> int:
    src = Path(sys.argv[1]).resolve()
    stem = Path(sys.argv[2]).resolve()
    stem.parent.mkdir(parents=True, exist_ok=True)

    board = pcbnew.LoadBoard(str(src))
    x0, y0, x1, y1 = cut_bbox(board)
    shift = pcbnew.VECTOR2I(-x0, -y0)
    for item in list(board.GetFootprints()) + list(board.GetTracks()) + list(board.GetDrawings()):
        item.Move(shift)
    for zone in board.Zones():
        zone.Move(shift)
    board.BuildConnectivity()

    # The router's board-edge model is an axis-aligned rectangle (see
    # `src/kicad.cpp`); official boards have rounded corners.  Replace the
    # outline with its bounding rectangle so the test bench matches what the tool
    # supports, and say so: the corners are then 3 mm larger than the real board.
    for d in list(board.GetDrawings()):
        if d.GetLayer() == pcbnew.Edge_Cuts:
            board.Remove(d)
    w, h = x1 - x0, y1 - y0
    corners = [(0, 0), (w, 0), (w, h), (0, h)]
    for k in range(4):
        seg = pcbnew.PCB_SHAPE(board)
        seg.SetShape(pcbnew.SHAPE_T_SEGMENT)
        seg.SetLayer(pcbnew.Edge_Cuts)
        seg.SetWidth(int(pcbnew.FromMM(0.05)))
        seg.SetStart(pcbnew.VECTOR2I(int(corners[k][0]), int(corners[k][1])))
        seg.SetEnd(pcbnew.VECTOR2I(int(corners[(k + 1) % 4][0]),
                                   int(corners[(k + 1) % 4][1])))
        board.Add(seg)

    routed = Path(f"{stem}_routed.kicad_pcb")
    pcbnew.SaveBoard(str(routed), board)
    print(f"wrote {routed}  outline {pcbnew.ToMM(x1 - x0)} x {pcbnew.ToMM(y1 - y0)} mm")

    # Same board with every track and via removed: placement + outline + pads.
    for track in list(board.GetTracks()):
        board.Remove(track)
    board.BuildConnectivity()
    bare = Path(f"{stem}_bare.kicad_pcb")
    pcbnew.SaveBoard(str(bare), board)

    pads = sum(1 for _ in board.GetPads())
    print(f"wrote {bare}  footprints={len(board.GetFootprints())} zones={len(board.Zones())}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
