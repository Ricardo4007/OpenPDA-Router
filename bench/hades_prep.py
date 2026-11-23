#!/usr/bin/env python3
"""Prepare the Hades Micro board for a from-scratch routing test.

Loads the KiCad 5 board with pcbnew, deletes every track and via, saves a
current-format board, and prints the net/part statistics used to choose a
routing order.

Usage:
  "<kicad>/bin/python.exe" bench/hades_prep.py \
      --board tests/hades/HadesMicro/HadesMicro.kicad_pcb \
      --output <tmp>/hades_stripped.kicad_pcb
"""

from __future__ import annotations

import argparse
import collections
from pathlib import Path


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", required=True)
    ap.add_argument("--output", required=True)
    args = ap.parse_args()

    import pcbnew

    board = pcbnew.LoadBoard(args.board)
    print("board:", args.board)
    box = board.GetBoardEdgesBoundingBox()
    print(f"size: {box.GetWidth() / 1e6:.2f} x {box.GetHeight() / 1e6:.2f} mm")
    print("copper layers:", board.GetCopperLayerCount())
    print("nets:", board.GetNetCount(), "footprints:", len(board.GetFootprints()))

    tracks = list(board.GetTracks())
    nseg = sum(1 for t in tracks if t.Type() == pcbnew.PCB_TRACE_T)
    nvia = sum(1 for t in tracks if t.Type() == pcbnew.PCB_VIA_T)
    print(f"tracks: {len(tracks)} ({nseg} segments, {nvia} vias) -> deleting")
    for t in tracks:
        board.Remove(t)

    ds = board.GetDesignSettings()
    def show(name, fn):
        try:
            print(f"{name}: {fn()}")
        except Exception as exc:  # noqa: BLE001 - API differs between versions
            print(f"{name}: ? ({exc})")
    show("min clearance (mm)", lambda: ds.m_MinClearance / 1e6)
    show("track width (mm)", lambda: ds.m_TrackWidth / 1e6)
    show("via diameter (mm)", lambda: ds.m_ViaDiameter / 1e6)
    show("via drill (mm)", lambda: ds.m_ViaDrill / 1e6)
    show("hole to hole (mm)", lambda: ds.m_HoleToHoleMin / 1e6)
    show("copper edge (mm)", lambda: ds.m_CopperEdgeClearance / 1e6)

    per_net = collections.Counter()
    refs = collections.defaultdict(set)
    for fp in board.GetFootprints():
        ref = fp.GetReference()
        for pad in fp.Pads():
            net = pad.GetNetname()
            if not net:
                continue
            per_net[net] += 1
            refs[net].add(ref)

    print("\nnets by pad count:")
    for net, n in per_net.most_common(40):
        r = ",".join(sorted(refs[net])[:8])
        more = "" if len(refs[net]) <= 8 else f",+{len(refs[net]) - 8}"
        print(f"  {n:3d}  {net:28s} {r}{more}")

    Path(args.output).parent.mkdir(parents=True, exist_ok=True)
    pcbnew.SaveBoard(args.output, board)
    print("\nwrote", args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
