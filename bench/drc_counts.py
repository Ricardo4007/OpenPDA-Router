"""Print KiCad's own unconnected/violation counts for one or more boards."""
from __future__ import annotations

import json
import sys


def main() -> int:
    for path in sys.argv[1:]:
        with open(path, encoding="utf-8") as f:
            d = json.load(f)
        v = d.get("violations", [])
        u = d.get("unconnected_items", [])
        kinds: dict[str, int] = {}
        for x in v:
            kinds[x["type"]] = kinds.get(x["type"], 0) + 1
        top = ", ".join(f"{n} {k}" for k, n in sorted(kinds.items(), key=lambda kv: -kv[1])[:4])
        print(f"{path}: unconnected={len(u)} violations={len(v)} [{top}]")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
