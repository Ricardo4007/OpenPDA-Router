"""Give every `(net "NAME")` node its numeric code.

The EAGLE import writes `(net "+5V")` on tracks and vias (name only) while KiCad
expects `(net 3 "+5V")`.  The router's pad reader also wants the numbered form,
so a name-only node makes a track look like it belongs to no net.  This rewrites
them all, using the same sorted-name numbering `eagle_nets.py` uses for pads.

Usage: normalize_net_nodes.py IN.kicad_pcb OUT.kicad_pcb
"""
from __future__ import annotations

import re
import sys
from pathlib import Path

NAME_ONLY = re.compile(r'\(net "([^"]+)"\)')


def main() -> int:
    src, dst = Path(sys.argv[1]), Path(sys.argv[2])
    text = src.read_text(encoding="utf-8")

    names = sorted({m.group(1) for m in NAME_ONLY.finditer(text)})
    code = {n: i + 1 for i, n in enumerate(names)}

    def repl(m: re.Match[str]) -> str:
        name = m.group(1)
        return f'(net {code[name]} "{name}")'

    out, n = NAME_ONLY.subn(repl, text)
    # The board-level table must exist too; add any name that is missing.
    table = "".join(
        f'\t(net {code[n2]} "{n2}")\n' for n2 in names if f'(net {code[n2]} "{n2}")' not in out
    )
    if table:
        anchor = out.index("\t(layers")
        out = out[:anchor] + table + out[anchor:]
    dst.write_text(out, encoding="utf-8")
    print(f"rewrote {n} name-only net node(s); {len(names)} distinct net(s)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
