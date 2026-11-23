"""Check that every CLI flag in main.cpp is documented in CLI.md.

Usage:
    python bench/check_cli_docs.py [--list]

Exit code 1 when a flag is undocumented or a documented flag no longer exists.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MAIN = ROOT / "src/main.cpp"
DOC = ROOT / "CLI.md"


def parser_flags() -> set[str]:
    text = MAIN.read_text(encoding="utf-8")
    return set(re.findall(r'k == "(--[a-z0-9-]+)"', text))


def doc_flags() -> set[str]:
    if not DOC.exists():
        return set()
    text = DOC.read_text(encoding="utf-8")
    return set(re.findall(r"`(--[a-z0-9-]+)", text))


# Flags that the CLI used to accept and the reference still mentions as removed.
RETIRED = {"--depth", "--keep-stubs"}
# Flags of *other* tools quoted in the reference (kicad-cli DRC workflow).
EXTERNAL = {"--refill-zones", "--save-board"}


def main() -> int:
    flags = parser_flags()
    if "--list" in sys.argv:
        print(" ".join(sorted(flags)))
        return 0
    documented = doc_flags()
    missing = sorted(flags - documented)
    stale = sorted(documented - flags - RETIRED - EXTERNAL)
    print(f"parser flags: {len(flags)}, documented: {len(documented)}")
    if missing:
        print("undocumented:", " ".join(missing))
    if stale:
        print("documented but not parsed:", " ".join(stale))
    return 1 if missing or stale else 0


if __name__ == "__main__":
    raise SystemExit(main())
