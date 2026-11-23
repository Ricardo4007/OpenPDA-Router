"""Inject nets into an EAGLE-imported KiCad board.

`kicad-cli pcb import --format eagle` copies the copper but leaves every pad with
no net (the connectivity lives in the schematic, which was not imported).  The
EAGLE `.brd` itself does carry it:

    <elements><element name="R1" package="R0603" .../></elements>
    <signals><signal name="GND"><contactref element="R1" pad="2"/> ...

so this maps (footprint reference, pad number) -> net name and writes the
`(net N "NAME")` nodes the KiCad file needs at both board and pad level.

Usage: eagle_nets.py IN.brd IN.kicad_pcb OUT.kicad_pcb
"""
from __future__ import annotations

import sys
import xml.etree.ElementTree as ET
from pathlib import Path


def eagle_netlist(brd: Path) -> dict[tuple[str, str], str]:
    root = ET.parse(brd).getroot()
    mapping: dict[tuple[str, str], str] = {}
    for signal in root.iter("signal"):
        name = signal.get("name")
        if not name:
            continue
        for ref in signal.findall("contactref"):
            element = ref.get("element")
            pad = ref.get("pad")
            if element and pad:
                mapping[(element, pad)] = name
    return mapping


def footprint_nodes(text: str):
    """Yield (start, end) of every top-level (footprint ...) node."""
    depth = 0
    start = -1
    for k, c in enumerate(text):
        if c == "(":
            depth += 1
            if depth == 2:
                start = k
        elif c == ")":
            if depth == 2 and start >= 0:
                if text[start : start + 10] == "(footprint":
                    yield start, k + 1
                start = -1
            depth -= 1
            if depth == 0:
                return


def pad_nodes(node: str):
    """Yield (start, end, number) for every (pad "N" ...) inside a footprint."""
    i = 0
    while True:
        i = node.find("(pad ", i)
        if i < 0:
            return
        depth = 0
        k = i
        while k < len(node):
            if node[k] == "(":
                depth += 1
            elif node[k] == ")":
                depth -= 1
                if depth == 0:
                    break
            k += 1
        quote = node.find('"', i)
        end_quote = node.find('"', quote + 1)
        yield i, k + 1, node[quote + 1 : end_quote]
        i = k + 1


def main() -> int:
    brd, src, dst = Path(sys.argv[1]), Path(sys.argv[2]), Path(sys.argv[3])
    nets = eagle_netlist(brd)
    text = src.read_text(encoding="utf-8")

    # Stable numbering by net name.
    names = sorted({n for n in nets.values()})
    code = {n: i + 1 for i, n in enumerate(names)}

    # 1. Board-level net table: insert right after the (general ...) node.
    table = "".join(f'\t(net {code[n]} "{n}")\n' for n in names)
    anchor = text.index("\t(layers")
    text = text[:anchor] + table + text[anchor:]

    # 2. Pad-level nets.
    pieces: list[str] = []
    last = 0
    assigned = 0
    missing = 0
    for start, end in footprint_nodes(text):
        node = text[start:end]
        ref_key = '(property "Reference" "'
        r = node.find(ref_key)
        if r < 0:
            continue
        r += len(ref_key)
        ref = node[r : node.find('"', r)]

        out_node: list[str] = []
        cursor = 0
        for ps, pe, number in pad_nodes(node):
            net = nets.get((ref, number))
            if net is None or net not in code:
                missing += 1
                continue
            pad = node[ps:pe]
            # Drop any existing net node, then add ours right after the pad head.
            cleaned = pad
            n = cleaned.find("(net ")
            if n >= 0:
                depth = 0
                k = n
                while k < len(cleaned):
                    if cleaned[k] == "(":
                        depth += 1
                    elif cleaned[k] == ")":
                        depth -= 1
                        if depth == 0:
                            break
                    k += 1
                cleaned = cleaned[:n] + cleaned[k + 1 :]
            head_end = cleaned.find("(", 6)  # first child after (pad "N" <attr> <shape>
            insert_at = head_end if head_end > 0 else len(cleaned) - 1
            pad_new = cleaned[:insert_at] + f'(net {code[net]} "{net}") ' + cleaned[insert_at:]
            out_node.append(node[cursor:ps])
            out_node.append(pad_new)
            cursor = pe
            assigned += 1
        out_node.append(node[cursor:])
        pieces.append(text[last:start])
        pieces.append("".join(out_node))
        last = end
    pieces.append(text[last:])
    dst.write_text("".join(pieces), encoding="utf-8")
    print(f"nets={len(names)} pads assigned={assigned} unmatched={missing}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
