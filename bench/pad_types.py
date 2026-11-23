"""Report pad types for the nets that still have opens (fanout diagnostic)."""

from __future__ import annotations

import collections
import sys

import pcbnew


def main() -> int:
    board = pcbnew.LoadBoard(sys.argv[1])
    nets = {n.strip() for n in open(sys.argv[2], encoding="utf-8").read().split(",") if n.strip()}
    kinds = collections.Counter()
    rows = []
    for fp in board.GetFootprints():
        for pad in fp.Pads():
            name = pad.GetNetname()
            if name not in nets:
                continue
            attr = pad.GetAttribute()
            kind = {pcbnew.PAD_ATTRIB_SMD: "SMD", pcbnew.PAD_ATTRIB_PTH: "THT",
                    pcbnew.PAD_ATTRIB_NPTH: "NPTH"}.get(attr, f"attr{attr}")
            kinds[kind] += 1
            rows.append((name, fp.GetReference(), pad.GetNumber(), kind,
                         pcbnew.ToMM(pad.GetSizeX()), pcbnew.ToMM(pad.GetSizeY()),
                         pcbnew.ToMM(pad.GetDrillSizeX())))
    print("pads on failing nets by type:", dict(kinds))
    print("total pads:", len(rows))
    for r in sorted(rows, key=lambda x: (x[3], x[0]))[:30]:
        print(f"  {r[0]:35s} {r[1]}.{r[2]:3s} {r[3]:4s} size {r[4]:.2f}x{r[5]:.2f} drill {r[6]:.2f}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
