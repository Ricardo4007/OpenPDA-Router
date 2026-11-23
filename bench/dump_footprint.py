"""Dump the text of a footprint (by reference) from a .kicad_pcb, for inspection."""

from __future__ import annotations

import re
import sys


def main() -> int:
    path, ref = sys.argv[1], sys.argv[2]
    s = open(path, encoding="utf-8").read()
    i = s.find(f'"{ref}"')
    if i < 0:
        print(f"{ref}: not found")
        return 1
    # Walk back to the enclosing `(footprint` node and forward to its close.
    start = s.rfind("(footprint", 0, i)
    depth = 0
    j = start
    while j < len(s):
        c = s[j]
        if c == '"':
            j += 1
            while j < len(s) and s[j] != '"':
                j += 2 if s[j] == "\\" else 1
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                break
        j += 1
    print(s[start : j + 1])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
