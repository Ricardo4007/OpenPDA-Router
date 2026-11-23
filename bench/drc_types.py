"""Group a kicad-cli DRC JSON report by violation type and severity."""

from __future__ import annotations

import collections
import json
import sys


def main() -> int:
    for path in sys.argv[1:]:
        d = json.load(open(path, encoding="utf-8"))
        by_type = collections.Counter()
        by_sev = collections.Counter()
        for v in d.get("violations", []):
            by_type[v.get("type", "?")] += 1
            by_sev[v.get("severity", "?")] += 1
        print(path)
        print(f"  unconnected={len(d.get('unconnected_items', []))} "
              f"violations={len(d.get('violations', []))} severity={dict(by_sev)}")
        for k, n in by_type.most_common(12):
            print(f"    {n:5d}  {k}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
