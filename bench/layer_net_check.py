"""Report which copper layers a given net's segments use (validates --net-layers)."""

from __future__ import annotations

import collections
import re
import sys


def main() -> int:
    path, net = sys.argv[1], sys.argv[2]
    s = open(path, encoding="utf-8").read()
    by_layer = collections.Counter()
    for m in re.finditer(r"\(segment(.*?)\n\t\)", s, re.S):
        body = m.group(1)
        if f'"{net}"' not in body:
            continue
        layer = re.search(r'\(layer "([^"]+)"\)', body)
        if layer:
            by_layer[layer.group(1)] += 1
    print(f"{net}: {dict(by_layer)}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
