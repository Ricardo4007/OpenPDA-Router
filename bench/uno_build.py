"""Build the UNO test bench with pcbnew only (no text surgery).

Steps, all through KiCad's own API so the output is always a valid board:

1. load the EAGLE-imported board (layers already repaired by `uno_fix_layers.py`),
2. read (element, pad) -> net from the original `.brd`,
3. create the nets and assign every pad,
4. translate so the outline starts at (0, 0),
5. replace the rounded outline with its bounding rectangle (the shape the router
   models),
6. save `_routed`, then delete tracks/vias and save `_bare`.

Usage: uno_build.py UNO.brd UNO_fixed.kicad_pcb out/uno
"""
from __future__ import annotations

import sys
import xml.etree.ElementTree as ET
from pathlib import Path

import pcbnew  # type: ignore[import-not-found]


def netlist(brd: Path) -> dict[tuple[str, str], str]:
    root = ET.parse(brd).getroot()
    out: dict[tuple[str, str], str] = {}
    for sig in root.iter("signal"):
        name = sig.get("name")
        if not name:
            continue
        for ref in sig.findall("contactref"):
            el, pad = ref.get("element"), ref.get("pad")
            if el and pad:
                out[(el, pad)] = name
    return out


def main() -> int:
    brd, src, stem = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    stem.parent.mkdir(parents=True, exist_ok=True)

    board = pcbnew.LoadBoard(str(src))
    if board is None:
        raise SystemExit(f"cannot load {src}")
    nets = netlist(brd)

    # --- nets ---------------------------------------------------------------
    made: dict[str, pcbnew.NETINFO_ITEM] = {}
    for name in sorted(set(nets.values())):
        item = pcbnew.NETINFO_ITEM(board, name)
        board.Add(item)
        made[name] = item

    # The importer appends a counter to references that would otherwise collide
    # (EAGLE's `POWER` becomes `POWER0`, `ICSP` becomes `ICSP0`/`ICSP1`), so a
    # pad is matched by exact reference first and then by "reference + digits",
    # keeping the candidate that actually has that pad number.
    by_ref = {fp.GetReference(): fp for fp in board.GetFootprints()}
    candidates: dict[str, list[object]] = {}
    for ref, fp in by_ref.items():
        candidates.setdefault(ref, [fp])
    for ref, fp in by_ref.items():
        head = ref.rstrip("0123456789")
        if head and head != ref:
            candidates.setdefault(head, []).append(fp)

    assigned = 0
    unresolved = 0
    for (ref, number), name in sorted(nets.items()):
        target = None
        for fp in candidates.get(ref, []):
            if any(p.GetNumber() == number for p in fp.Pads()):
                target = fp
                break
        if target is None:
            unresolved += 1
            continue
        for pad in target.Pads():
            if pad.GetNumber() == number:
                pad.SetNet(made[name])
                assigned += 1
    board.BuildConnectivity()
    print(f"nets={len(made)} pads assigned={assigned} unresolved={unresolved}")

    # --- placement ----------------------------------------------------------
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

    # --- outline: bounding rectangle ---------------------------------------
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
    print(f"wrote {routed}  {pcbnew.ToMM(w):.2f} x {pcbnew.ToMM(h):.2f} mm  "
          f"footprints={len(board.GetFootprints())} zones={len(board.Zones())}")

    # --- bare ---------------------------------------------------------------
    for t in list(board.GetTracks()):
        board.Remove(t)
    board.BuildConnectivity()
    bare = Path(f"{stem}_bare.kicad_pcb")
    pcbnew.SaveBoard(str(bare), board)
    print(f"wrote {bare}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
