#!/usr/bin/env python
"""One-command performance entry for the two benchmark boards.

Runs the STM32 reference (signals then GND) and, unless disabled, the Hades
Micro bench driver.  Records wall clock, opens, output SHA-256 and KiCad DRC
counts by class, then prints a `PERF_TUNING_LOG.md` entry.

The two benchmark boards are fixed by policy (`PERF_BACKLOG.md`):
`tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb` and
`tests/hades/HadesMicro/HadesMicro.kicad_pcb`.  s17, bare 4-layer and 17-open
are correctness smoke tests, not benchmarks.

Usage::

    uv run python bench/perf_bench.py --out-dir %TEMP%\\opencode\\perf --tag p0
    uv run python bench/perf_bench.py --router build/openpda-route.exe `
        --out-dir %TEMP%\\opencode\\perf --tag e1 --append-log

Never edits the tuning log unless `--append-log` is given.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
STM32 = REPO / "tests" / "stm32" / "cmiv-stm32f103c8-bare.kicad_pcb"
HADES = REPO / "tests" / "hades" / "HadesMicro" / "HadesMicro.kicad_pcb"
DEFAULT_ROUTER = REPO / "build" / "openpda-route.exe"
LOG = REPO / "PERF_TUNING_LOG.md"

STM32_RULES = {
    "clearance": 0.2, "track": 0.2, "via": 0.6, "drill": 0.3,
    "hole": 0.25, "edge": 0.5,
}
HADES_RULES = {
    "clearance": 0.15, "track": 0.25, "via": 0.8, "drill": 0.4,
    "hole": 0.25, "edge": 0.5,
}


def kicad_home() -> Path:
    env = os.environ.get("KICAD_HOME")
    if env:
        return Path(env)
    for candidate in (Path(r"D:\ProgramFiles\KiCad10"),
                      Path(r"C:\Program Files\KiCad\10.0"),
                      Path(r"C:\Program Files\KiCad\9.0")):
        if (candidate / "bin" / "kicad-cli.exe").is_file():
            return candidate
    raise SystemExit("KiCad not found; set KICAD_HOME")


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def source_hash() -> str:
    """Hash every router source/header so a log entry names the source state."""
    files = sorted((REPO / "src").glob("*")) + \
            sorted((REPO / "include").rglob("*.hpp"))
    h = hashlib.sha256()
    for p in files:
        if p.is_file() and p.suffix in {".cpp", ".hpp", ".inc", ".cu"}:
            h.update(str(p.relative_to(REPO)).encode())
            h.update(p.read_bytes())
    return h.hexdigest().upper()


def git_state() -> str:
    try:
        head = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--short", "HEAD"],
                              capture_output=True, text=True, check=False).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(REPO), "status", "--porcelain"],
                               capture_output=True, text=True, check=False).stdout.strip()
    except OSError:
        return "git unavailable"
    return f"{head or '?'}{' +dirty' if dirty else ''}"


def run(cmd: list[str], *, timeout: float, cwd: Path | None = None) -> tuple[int, str, float]:
    t0 = time.perf_counter()
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=timeout, cwd=str(cwd or REPO),
                           check=False)
        return p.returncode, (p.stdout or "") + (p.stderr or ""), time.perf_counter() - t0
    except subprocess.TimeoutExpired:
        return -9, "<timeout>", time.perf_counter() - t0


def drc(env: Path, board: Path, report: Path, rules: dict[str, float]) -> dict:
    """Run kicad-cli DRC with a project that matches the router rules."""
    report.unlink(missing_ok=True)
    project = board.with_suffix(".kicad_pro")
    cmd = [sys.executable, str(REPO / "bench/make_project.py"),
           "--output", str(project),
           "--clearance", str(rules["clearance"]), "--track", str(rules["track"]),
           "--via", str(rules["via"]), "--drill", str(rules["drill"]),
           "--hole", str(rules["hole"]), "--edge", str(rules["edge"])]
    subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8",
                   errors="replace", check=False)
    cli = env / "bin" / "kicad-cli.exe"
    subprocess.run([str(cli), "pcb", "drc", "--refill-zones", "--format", "json",
                    "-o", str(report), str(board)],
                   capture_output=True, text=True, encoding="utf-8", errors="replace",
                   cwd=str(board.parent), check=False)
    if not report.is_file():
        return {"error": "kicad-cli did not write the DRC report"}
    data = json.loads(report.read_text(encoding="utf-8"))
    kinds: dict[str, int] = {}
    severities: dict[str, int] = {}
    for v in data.get("violations", []):
        kinds[v.get("type", "?")] = kinds.get(v.get("type", "?"), 0) + 1
        sev = v.get("severity", "?")
        severities[sev] = severities.get(sev, 0) + 1
    # lib_footprint_mismatch is an environment artifact (no footprint libs),
    # not router-created copper.
    copper = sum(n for k, n in kinds.items() if k != "lib_footprint_mismatch")
    return {
        "unconnected": len(data.get("unconnected_items", [])),
        "violations": len(data.get("violations", [])),
        "copper_violations": copper,
        "classes": kinds,
        "severities": severities,
    }


def route_stm32(router: Path, out: Path) -> dict:
    out.mkdir(parents=True, exist_ok=True)
    result: dict = {}
    sig = out / "signals.kicad_pcb"
    sig_rep = out / "signals.json"
    gnd = out / "gnd.kicad_pcb"
    gnd_rep = out / "gnd.json"
    for stale in (sig, sig_rep, gnd, gnd_rep):
        stale.unlink(missing_ok=True)

    rc, text, wall = run([str(router), "--board", str(STM32), "--output", str(sig),
                          "--phase", "signals", "--report", str(sig_rep),
                          "--time-budget", "400", "--quiet"], timeout=900)
    if rc != 0 or not sig_rep.is_file():
        return {"error": f"signals failed rc={rc}", "text": text[-2000:]}
    rep = json.loads(sig_rep.read_text(encoding="utf-8"))
    result["signals"] = {
        "wall_s": wall, "open_before": rep["open_before_total"],
        "open_after": rep["open_after_total"], "sha256": sha256(sig),
    }

    rc, text, wall = run([str(router), "--board", str(sig), "--output", str(gnd),
                          "--phase", "gnd", "--report", str(gnd_rep),
                          "--time-budget", "400", "--quiet"], timeout=900)
    if rc != 0 or not gnd_rep.is_file():
        return {"error": f"gnd failed rc={rc}", "text": text[-2000:], **result}
    rep = json.loads(gnd_rep.read_text(encoding="utf-8"))
    result["gnd"] = {
        "wall_s": wall, "open_before": rep["open_before_total"],
        "open_after": rep["open_after_total"], "sha256": sha256(gnd),
    }
    return result


def route_hades(router: Path, out: Path) -> dict:
    out.mkdir(parents=True, exist_ok=True)
    rc, text, wall = run([sys.executable, str(REPO / "bench/hades_route.py"),
                          "--board", str(HADES), "--out-dir", str(out),
                          "--router", str(router), "--close-rounds", "1"],
                         timeout=3600)
    result: dict = {"full_bench_s": wall, "rc": rc}
    for key, pattern in (
        ("signals", r"signals:\s*(\d+)\s*->\s*(\d+)\s*open,\s*([\d.]+)\s*s"),
        ("gnd", r"gnd:\s*(\d+)\s*->\s*(\d+)\s*open,\s*([\d.]+)\s*s"),
        ("drc", r"drc:\s*(\d+)\s*unconnected,\s*(\d+)\s*violations"),
        ("prune", r"post-refill prune:.*?\((\w+)\)"),
    ):
        m = re.search(pattern, text)
        if not m:
            continue
        if key in ("signals", "gnd"):
            result[key] = {"open_before": int(m.group(1)), "open_after": int(m.group(2)),
                           "wall_s": float(m.group(3))}
        elif key == "drc":
            result["drc"] = {"unconnected": int(m.group(1)), "violations": int(m.group(2))}
        else:
            result["prune"] = m.group(1)
    for name in ("signals", "gnd"):
        board = out / f"{name}.kicad_pcb"
        if board.is_file():
            result.setdefault(name, {})["sha256"] = sha256(board)
    if rc != 0:
        result["text"] = text[-3000:]
    return result


def log_entry(tag: str, router: Path, stm32: dict, hades: dict | None) -> str:
    lines = [
        f"## {time.strftime('%Y-%m-%d')} - {tag}",
        "",
        f"- Build / SHA-256: `{router.relative_to(REPO) if router.is_relative_to(REPO) else router}` "
        f"`{sha256(router)}`",
        f"- Source state: {git_state()}  source hash `{source_hash()}`",
        "- Board: `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`",
    ]
    if "error" in stm32:
        lines.append(f"- STM32: **failed**: {stm32['error']}")
    else:
        s, g = stm32.get("signals", {}), stm32.get("gnd", {})
        lines += [
            f"- STM32 signals: {s.get('open_before')} -> {s.get('open_after')} opens, "
            f"{s.get('wall_s', 0):.2f} s; board `{s.get('sha256')}`",
            f"- STM32 GND: {g.get('open_before')} -> {g.get('open_after')} opens, "
            f"{g.get('wall_s', 0):.2f} s; board `{g.get('sha256')}`",
        ]
        d = stm32.get("drc")
        if d:
            lines.append(f"- STM32 DRC (signals+GND): {d.get('unconnected')} unconnected / "
                         f"{d.get('violations')} violations "
                         f"({d.get('copper_violations')} copper, "
                         f"{d.get('classes', {})})")
    if hades is not None:
        lines.append("- Board: `tests/hades/HadesMicro/HadesMicro.kicad_pcb`")
        if "error" in hades:
            lines.append(f"- Hades: **failed**: {hades['error']}")
        else:
            s, g = hades.get("signals", {}), hades.get("gnd", {})
            lines += [
                f"- Hades signals: {s.get('open_before')} -> {s.get('open_after')} opens, "
                f"{s.get('wall_s', 0):.2f} s; board `{s.get('sha256')}`",
                f"- Hades GND: {g.get('open_before')} -> {g.get('open_after')} opens, "
                f"{g.get('wall_s', 0):.2f} s; board `{g.get('sha256')}`",
                f"- Hades full bench: {hades.get('full_bench_s', 0):.1f} s",
            ]
            d = hades.get("drc")
            if d:
                lines.append(f"- Hades DRC (bench): {d['unconnected']} unconnected / "
                             f"{d['violations']} violations")
    lines += ["- Quality class: exact | gated (fill in)", "- Verdict: informational", ""]
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--router", type=Path, default=DEFAULT_ROUTER)
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--tag", default=time.strftime("%Y-%m-%d-%H%M"))
    ap.add_argument("--skip-stm32", action="store_true")
    ap.add_argument("--skip-hades", action="store_true")
    ap.add_argument("--append-log", action="store_true")
    args = ap.parse_args()

    router = args.router.resolve()
    if not router.is_file():
        raise SystemExit(f"router missing: {router}")
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    kh = kicad_home()

    stm32: dict = {}
    if not args.skip_stm32:
        print(f"STM32: {STM32.name}")
        stm32 = route_stm32(router, out / "stm32")
        if "error" in stm32:
            print(f"  FAILED: {stm32['error']}")
        else:
            print(f"  signals {stm32['signals']['open_after']} open "
                  f"{stm32['signals']['wall_s']:.2f} s, "
                  f"gnd {stm32['gnd']['open_after']} open {stm32['gnd']['wall_s']:.2f} s")
            board = out / "stm32" / "gnd.kicad_pcb"
            stm32["drc"] = drc(kh, board, out / "stm32" / "drc.json", STM32_RULES)
            d = stm32["drc"]
            print(f"  DRC {d.get('unconnected')} unconnected / {d.get('violations')} "
                  f"violations ({d.get('copper_violations')} copper)")

    hades: dict | None = None
    if not args.skip_hades:
        print(f"Hades: {HADES.name}")
        hades = route_hades(router, out / "hades")
        if "error" in hades:
            print(f"  FAILED: {hades['error']}")
        else:
            print(f"  signals {hades.get('signals', {}).get('open_after')} open "
                  f"{hades.get('signals', {}).get('wall_s', 0):.2f} s, "
                  f"gnd {hades.get('gnd', {}).get('open_after')} open "
                  f"{hades.get('gnd', {}).get('wall_s', 0):.2f} s, "
                  f"bench {hades.get('full_bench_s', 0):.1f} s")

    summary = {
        "tag": args.tag, "router": str(router), "router_sha256": sha256(router),
        "source_hash": source_hash(), "git": git_state(),
        "stm32": stm32, "hades": hades, "date": time.strftime("%Y-%m-%d %H:%M:%S"),
    }
    (out / "perf.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    entry = log_entry(args.tag, router, stm32, hades)
    print()
    print(entry)
    if args.append_log:
        with LOG.open("a", encoding="utf-8") as f:
            f.write("\n" + entry + "\n")
        print(f"appended to {LOG.relative_to(REPO)}")
    return 0 if "error" not in stm32 and (hades is None or "error" not in hades) else 1


if __name__ == "__main__":
    raise SystemExit(main())
