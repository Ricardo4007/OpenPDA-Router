"""Report the size and shape of a .kicad_pcb so test boards can be compared."""
from __future__ import annotations

import sys
from pathlib import Path

import pcbnew  # type: ignore[import-not-found]


def main() -> int:
    for arg in sys.argv[1:]:
        board = pcbnew.LoadBoard(str(Path(arg)))
        if board is None:
            print(f"{arg}: cannot load")
            continue
        xs: list[int] = []
        ys: list[int] = []
        for d in board.GetDrawings():
            if d.GetLayer() != pcbnew.Edge_Cuts:
                continue
            box = d.GetBoundingBox()
            xs += [box.GetLeft(), box.GetRight()]
            ys += [box.GetTop(), box.GetBottom()]
        w = pcbnew.ToMM(max(xs) - min(xs)) if xs else 0.0
        h = pcbnew.ToMM(max(ys) - min(ys)) if ys else 0.0
        pads = sum(len(f.Pads()) for f in board.GetFootprints())
        tracks = len(board.GetTracks())
        nets = len([n for n in board.GetNetsByName() if str(n)])
        copper = [l for l in range(pcbnew.PCB_LAYER_ID_COUNT)
                  if pcbnew.IsCopperLayer(l) and board.IsLayerEnabled(l)]
        print(f"{Path(arg).name}: {w:.1f} x {h:.1f} mm, {len(copper)} copper layers, "
              f"nets={nets}, footprints={len(board.GetFootprints())}, pads={pads}, "
              f"tracks+vias={tracks}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
