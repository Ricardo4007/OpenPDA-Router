"""Count KiCad's own ratsnest lines per net, so the router's GND model can be
checked against the authority instead of against itself.
"""
from __future__ import annotations

import sys
from collections import Counter

import pcbnew  # type: ignore[import-not-found]


def main() -> int:
    board = pcbnew.LoadBoard(sys.argv[1])
    board.BuildConnectivity()
    conn = board.GetConnectivity()
    counts: Counter[str] = Counter()
    total = 0
    for net in board.GetNetsByName().values():
        code = net.GetNetCode()
        if code <= 0:
            continue
        try:
            ends = conn.GetRatsnestForNet(code)
        except Exception:  # noqa: BLE001 - API surface differs across releases
            ends = []
        if not ends:
            continue
        # Each ratnest line has two ends; count one line per pair.
        n = len(ends) // 2 if len(ends) % 2 == 0 else len(ends)
        counts[net.GetNetname()] = n
        total += n
    for name, n in counts.most_common():
        print(f"{n:4d}  {name}")
    print(f"total ratsnest lines: {total}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
