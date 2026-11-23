"""Report which copper layers a routed board actually uses.

Reads only `(segment ... (layer ...))` and `(via ... (layers ...))` nodes, so it
reports what the file says rather than what the router intended.
"""

from __future__ import annotations

import collections
import re
import sys


def main() -> int:
    for path in sys.argv[1:]:
        text = open(path, encoding="utf-8").read()
        segs = collections.Counter(
            m.group(1) for m in re.finditer(r"\(segment(.*?)\n\t\)", text, re.S)
            for m in [re.search(r'\(layer "([^"]+)"\)', m.group(1))] if m
        )
        vias = collections.Counter(
            m.group(1).replace('"', "")
            for m in re.finditer(r"\(via(.*?)\n\t\)", text, re.S)
            for m in [re.search(r"\(layers ([^)]*)\)", m.group(1))] if m
        )
        copper = len(re.findall(r'\(layers\s*\((?:[^()]|\([^()]*\))*\.Cu"', text))
        names = re.findall(r'\(\d+ "([^"]*\.Cu)"', text)
        print(path)
        print(f"  copper layers declared: {len([n for n in names if n.endswith('.Cu')])}  {names}")
        print(f"  segments by layer: {dict(segs)}")
        print(f"  vias: {dict(vias)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
