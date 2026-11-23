#!/usr/bin/env python3
"""M0 of PLAN_GLOBAL.md: run, classify the residual, optionally DRC.

The planner can only help with a connection that has *some* path.  This script
answers, for a board and a chain of routing passes:

  * how many connections are still open after each run,
  * what the residual looks like when each connection is probed on its own
    (`legal` = a path exists with foreign copper as a wall, `ripped` = only a
    path through copper, `blocked` = no path at all),
  * what kicad-cli says, when asked.

Classification is done by the router itself (`--plan-probe`), so it uses the
same raster, via keepout and layer masks as the search.  `--time-budget 0
--no-stitch` makes the probe run mutate nothing.

Examples
--------
  python bench/plan_eval.py --board b.kicad_pcb --out-dir tmp/eval \
      --extra "--clearance 0.1524 --via-diameter 0.7 --via-drill 0.3 \
               --hole-to-hole 0.305 --edge-clearance 0.254"

  # determinism gate: same input twice, same numbers
  python bench/plan_eval.py --board b.kicad_pcb --out-dir tmp/eval \
      --repeat 2 --extra "..."

  # DRC (board project must sit next to the output for kicad-cli)
  python ... --drc --kicad-cli "D:/ProgramFiles/KiCad10/bin/kicad-cli.exe" \
      --project b.kicad_pro
"""

from __future__ import annotations

import argparse
import json
import shlex
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROUTER = ROOT / "build/openpda-route.exe"


def run(cmd: list[str], cwd: Path | None = None) -> tuple[int, str]:
    print("$", " ".join(shlex.quote(c) for c in cmd))
    p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)
    if p.returncode != 0:
        sys.stderr.write(p.stdout)
        sys.stderr.write(p.stderr)
    return p.returncode, p.stdout + p.stderr


def load_report(path: Path) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def one_run(router: Path, board: Path, out: Path, report: Path, extra: list[str]) -> dict:
    cmd = [str(router), "--board", str(board), "--output", str(out), "--phase",
           "signals", "--report", str(report)] + extra
    code, log = run(cmd)
    if code != 0:
        return {"error": f"router exit {code}", "log": log[-2000:]}
    return load_report(report)


def probe_residual(router: Path, board: Path, out_dir: Path, extra: list[str]) -> dict:
    """Classify every failing connection without changing the board.

    `--time-budget 0 --no-stitch` skips the pass loop and the stitch pass, so
    the probe sees exactly the input board.
    """
    out = out_dir / "probe_board.kicad_pcb"
    report = out_dir / "probe_report.json"
    probe = out_dir / "residual.json"
    cmd = [str(router), "--board", str(board), "--output", str(out), "--phase",
           "signals", "--report", str(report), "--time-budget", "0", "--no-stitch",
           "--plan-probe", str(probe), "--plan-nets", "999"] + extra
    code, log = run(cmd)
    if code != 0 or not probe.exists():
        return {"error": f"router exit {code}", "log": log[-2000:]}
    return json.loads(probe.read_text(encoding="utf-8"))


def drc(kicad_cli: Path, board: Path, project: Path | None, out_dir: Path) -> dict:
    out_dir.mkdir(parents=True, exist_ok=True)
    work = out_dir / "drc_board.kicad_pcb"
    shutil.copy2(board, work)
    if project is not None and project.exists():
        shutil.copy2(project, work.with_suffix(".kicad_pro"))
    report = out_dir / "drc.json"
    cmd = [str(kicad_cli), "pcb", "drc", "--format", "json", "--output",
           str(report), str(work)]
    code, _ = run(cmd)
    if code != 0 or not report.exists():
        return {"error": f"kicad-cli exit {code}"}
    d = json.loads(report.read_text(encoding="utf-8"))
    return {
        "unconnected": len(d.get("unconnected_items", [])),
        "violations": len(d.get("violations", [])),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--board", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--router", default=str(DEFAULT_ROUTER))
    ap.add_argument("--chain", type=int, default=1,
                    help="routing passes, each on the previous output (default 1)")
    ap.add_argument("--repeat", type=int, default=1,
                    help="run the whole chain N times and compare (determinism gate)")
    ap.add_argument("--extra", default="", help="extra router arguments, quoted")
    ap.add_argument("--no-probe", action="store_true", help="skip residual classification")
    ap.add_argument("--drc", action="store_true")
    ap.add_argument("--kicad-cli", default="")
    ap.add_argument("--project", default="", help=".kicad_pro copied next to the DRC board")
    args = ap.parse_args()

    router = Path(args.router)
    board = Path(args.board)
    out_dir = Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    extra = shlex.split(args.extra)
    if not board.exists():
        sys.stderr.write(f"missing board: {board}\n")
        return 2

    signatures: list[tuple] = []
    last_board = board
    last_report: dict = {}
    for rep in range(args.repeat):
        cur = board
        for i in range(args.chain):
            out = out_dir / f"r{rep}_c{i}.kicad_pcb"
            report = out_dir / f"r{rep}_c{i}.json"
            data = one_run(router, cur, out, report, extra)
            if "error" in data:
                sys.stderr.write(data.get("log", ""))
                return 1
            print(f"run {rep}.{i}: {data.get('open_before_total')} -> "
                  f"{data.get('open_after_total')} open, "
                  f"{data.get('violations')} violation(s), "
                  f"{data.get('seconds', 0):.1f} s, {data.get('backend')}")
            cur = out
            last_board, last_report = out, data
        sig = (last_report.get("open_after_total"), last_report.get("violations"),
               last_report.get("plan", {}).get("candidates"))
        signatures.append(sig)

    if not args.no_probe:
        probe = probe_residual(router, last_board, out_dir, extra)
        if "error" not in probe:
            last_report["probe"] = probe
        else:
            sys.stderr.write(probe.get("log", ""))
            return 1

    if args.repeat > 1:
        same = len(set(signatures)) == 1
        print(f"determinism: {'PASS' if same else 'FAIL'} {signatures}")
        if not same:
            return 1

    probe = last_report.get("probe")
    if probe:
        print(f"residual: legal {probe['legal']}, need a rip {probe['ripped']}, "
              f"blocked {probe['blocked']}")
        for c in probe["connections"]:
            if c["class"] != "legal":
                print(f"  {c['class']:7s} {c['net']:40s} gap {c['gap_mm']:.2f} mm"
                      + (f", {c['rips']} rip(s)" if c["rips"] >= 0 else ""))

    plan = last_report.get("plan") or {}
    print("planner: {candidates} candidate(s), {selected} committed, {ripped} rip(s), "
          "{conflicts} conflict(s), {cegar} CEGAR solve(s), {seconds:.1f} s".format(
              candidates=plan.get("candidates", 0), selected=plan.get("selected", 0),
              ripped=plan.get("ripped", 0), conflicts=plan.get("conflicts", 0),
              cegar=plan.get("cegar", 0), seconds=plan.get("seconds", 0.0)))

    if args.drc:
        if not args.kicad_cli:
            sys.stderr.write("--drc needs --kicad-cli\n")
            return 2
        d = drc(Path(args.kicad_cli), last_board, Path(args.project) if args.project else None,
                out_dir)
        print("drc:", d)
        if "error" in d:
            return 1

    (out_dir / "summary.json").write_text(
        json.dumps({"last": last_report, "signatures": signatures}, indent=1,
                   ensure_ascii=False), encoding="utf-8")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
