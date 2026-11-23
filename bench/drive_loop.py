"""Drive route -> refill -> DRC on one board until kicad-cli stops improving."""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

BIN = Path(os.environ.get("OPENPDA_BIN", "build/openpda-route.exe"))
KPY = Path(r"D:\ProgramFiles\KiCad10\bin\python.exe")
KCLI = Path(r"D:\ProgramFiles\KiCad10\bin\kicad-cli.exe")


def counts(json_path: Path) -> tuple[int, int]:
    with open(json_path, encoding="utf-8") as f:
        d = json.load(f)
    return len(d.get("unconnected_items", [])), len(d.get("violations", []))


def drc(pcb: Path, out: Path) -> tuple[int, int]:
    subprocess.run([str(KCLI), "pcb", "drc", "--format", "json", "--output", str(out), str(pcb)],
                   check=False, capture_output=True)
    return counts(out) if out.exists() else (-1, -1)


def main() -> int:
    bare, work = Path(sys.argv[1]), Path(sys.argv[2])
    work.mkdir(parents=True, exist_ok=True)
    cur = work / "cur.kicad_pcb"
    shutil.copyfile(bare, cur)

    best = 10**9
    best_pcb = cur
    step = 0
    for _ in range(6):
        for phase in ("signals", "gnd", "targeted"):
            step += 1
            nxt = work / f"s{step}.kicad_pcb"
            cmd = [str(BIN), "--board", str(cur), "--output", str(nxt), "--phase",
                   "signals" if phase != "gnd" else "gnd",
                   "--report", str(work / f"r{step}.json"),
                   "--time-budget", os.environ.get("OPENPDA_BUDGET", "300")]
            # Board-specific design rules: the router does not read `.kicad_pro`
            # yet, so a caller that wants the board's own rules passes them here
            # (space separated), e.g.
            #   OPENPDA_RULES="--via-diameter 0.7 --clearance 0.1524"
            cmd += os.environ.get("OPENPDA_RULES", "").split()
            if phase == "targeted":
                cmd += ["--nets", os.environ.get("OPENPDA_TARGETED", "+3.3V,+3.3VA,/HSE_IN")]
            subprocess.run(cmd, check=False, capture_output=True)
            if not nxt.exists():
                print(f"step {step} {phase}: no output")
                continue
            subprocess.run([str(KPY), "tools/refill_zones.py", "--board", str(nxt),
                            "--report", str(work / f"f{step}.json")],
                           check=False, capture_output=True)
            u, v = drc(nxt, work / f"d{step}.json")
            print(f"step {step} {phase:8s}: unconnected={u} violations={v}", flush=True)
            cur = nxt
            if u < best:
                best, best_pcb = u, nxt
        if best == 0:
            break
    print(f"BEST unconnected={best} board={best_pcb}")
    u, v = drc(best_pcb, work / "best.json")
    print(f"BEST DRC: unconnected={u} violations={v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
