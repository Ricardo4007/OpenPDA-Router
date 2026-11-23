"""Print a few DRC violations of one type, with the item descriptions."""

from __future__ import annotations

import json
import sys


def main() -> int:
    path, kind = sys.argv[1], sys.argv[2]
    limit = int(sys.argv[3]) if len(sys.argv) > 3 else 3
    d = json.load(open(path, encoding="utf-8"))
    shown = 0
    for v in d.get("violations", []):
        if v.get("type") != kind:
            continue
        print(f"--- {v.get('type')} [{v.get('severity')}] {v.get('description','')}")
        for it in v.get("items", []):
            print(f"    {it.get('description','')} at {it.get('pos')}")
        shown += 1
        if shown >= limit:
            break
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
