"""Turn `custom` pads into rectangles of the same size and net.

The router supports smd / thru_hole / connect pads with circle, rect, roundrect,
oval and trapezoid shapes; KiCad's `custom` pads (USB shield, antenna) are not
parsed.  This rewrites the shape token only, keeping size, position, layers,
drill and net, so the pad stays a conservative obstacle of the same extent.

Usage: downgrade_custom_pads.py IN.kicad_pcb OUT.kicad_pcb
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

PAD = re.compile(r'(\(pad "[^"]*"\s+\S+\s+)custom\b')


def main() -> int:
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    text = src.read_text(encoding="utf-8")
    out, n = PAD.subn(r"\1rect", text)
    dst.write_text(out, encoding="utf-8")
    print(f"downgraded {n} custom pad(s) to rect")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
