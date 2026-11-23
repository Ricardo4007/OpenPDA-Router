#!/usr/bin/env python3
"""Route the Hades Micro flight controller from scratch, in a purpose order.

The board is a 5x5 cm, 4-layer STM32F4 flight controller (IMU/baro/mag, SPI
flash, USB, GPS/SBUS/TELEM headers, 8 PWM outputs).  Its original routing is
removed first (tracks and vias only; pads and the four copper zones stay).

Order (why):
  1. HSE / NRST / USB      -- short, noise-sensitive, must escape the MCU first
  2. I2C / SPI / INT       -- the sensor buses the board exists for
  3. UART / SBUS / TELEM   -- board-edge connectors
  4. PWM / LEDs            -- outputs, long but forgiving
  5. +3V3 / VCC / VDDA     -- power, last among signals so it uses what is left
  6. GND                   -- separate phase, fills the remaining space

The order is a router parameter (`--net-order`), not a separate invocation: one
grid and one congestion history are shared, so later nets can still negotiate
with earlier ones.  After the first pass a targeted, non-destructive closing
pass retries only the nets the DRC still reports.

Usage:
  python bench/hades_route.py --board tests/hades/HadesMicro/HadesMicro.kicad_pcb \
      --out-dir <tmp>/hades_run [--no-fanout] [--close-rounds 1]
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ROUTER = ROOT / "build/openpda-route.exe"
KICAD_CLI = Path(r"D:\ProgramFiles\KiCad10\bin\kicad-cli.exe")
KICAD_PYTHON = KICAD_CLI.with_name("python.exe")

# Purpose order.  Names are the schematic names; nets not listed keep the
# router's difficulty order after these.
ORDER = [
    "HSE_IN", "HSE_OUT", "NRST",
    "USB_CONN_D+", "USB_CONN_D-", "USB_CONV_D+", "USB_CONV_D-",
    "I2C1_SCL", "I2C1_SDA", "I2C3_SCL", "I2C3_SDA",
    "SPI1_SCK", "SPI1_MISO", "SPI1_MOSI", "SPI1_CS", "FLASH_!WP",
    "INT_ACC", "INT_GYR", "INT_MAG", "INT_BAR",
    "UART1_TX", "UART1_RX", "UART2_TX", "UART2_RX",
    "UART3_TX", "UART3_RX", "UART4_TX", "UART4_RX", "UART4_RX_INV",
    "TIM2_CH1", "TIM2_CH2", "TIM2_CH3", "TIM2_CH4",
    "LED_A", "LED_B", "LED_C", "LED_D",
    "+3V3", "VCC", "VDDA",
]
RULES = ["--clearance", "0.15", "--track-width", "0.25", "--via-diameter", "0.8",
         "--via-drill", "0.4", "--hole-to-hole", "0.25", "--edge-clearance", "0.5"]
FANOUT = ["--fanout", "--fanout-via", "--fanout-width", "0.2"]
SCHEDULE = ["--batch", "7", "--pair-order", "nearest", "--cycles", "2"]


def run(cmd: list[str], *, strict: bool = False) -> str:
    print("$", " ".join(str(c) for c in cmd))
    # kicad-cli prints UTF-8; the Windows default (GBK here) cannot decode it.
    p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if p.returncode != 0:
        sys.stderr.write(p.stdout)
        sys.stderr.write(p.stderr)
        if strict:
            raise SystemExit(f"command failed with exit {p.returncode}: {cmd[0]}")
    return p.stdout + p.stderr


def route(router: Path, board: Path, out: Path, report: Path, phase: str,
          extra: list[str], time_budget: int) -> dict:
    # A refusal (exit 3) writes the report but no board.  Without removing the
    # old files a reused --out-dir silently accepts stale copper and a stale
    # report, which is how a failed run used to look like success.
    for stale in (out, report):
        if stale.exists():
            stale.unlink()
    text = run([router, "--board", board, "--output", out, "--phase", phase,
                "--report", report, "--time-budget", str(time_budget)] + extra + RULES,
               strict=True)
    if not out.is_file():
        raise SystemExit(f"router did not write {out}:\n{text}")
    return json.loads(report.read_text(encoding="utf-8"))


def drc(out_dir: Path, board: Path, tag: str) -> tuple[dict, Path]:
    """Refill zones, run DRC, and return both the report and a unique refilled board.

    `tag` matters: every call used to write the same `drc/route.kicad_pcb`, so a
    rejected later round overwrote the best board and the "keeping the previous
    best" branch copied the rejected one back.
    """
    work = out_dir / "drc"
    work.mkdir(parents=True, exist_ok=True)
    pc = work / f"{tag}.kicad_pcb"
    shutil.copy2(board, pc)
    run([sys.executable, ROOT / "bench/make_project.py",
         "--output", pc.with_suffix(".kicad_pro")])
    report = work / f"{tag}.json"
    run([KICAD_CLI, "pcb", "drc", "--refill-zones", "--save-board",
         "--format", "json", "--output", report, pc])
    if not report.is_file():
        raise SystemExit(f"kicad-cli did not write {report}")
    return json.loads(report.read_text(encoding="utf-8")), pc


def unconnected_nets(d: dict) -> list[str]:
    names: list[str] = []
    for u in d.get("unconnected_items", []):
        for item in u.get("items", []):
            m = re.search(r"\[([^\]]*)\]", item.get("description", ""))
            if not m:
                continue
            net = m.group(1)
            if net and net != "GND" and net not in names:
                names.append(net)
    return names


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--board", required=True)
    ap.add_argument("--out-dir", required=True)
    ap.add_argument("--router", default=str(DEFAULT_ROUTER))
    ap.add_argument("--no-fanout", action="store_true")
    ap.add_argument("--no-refill", action="store_true")
    ap.add_argument("--close-rounds", type=int, default=1)
    args = ap.parse_args()

    out = Path(args.out_dir)
    out.mkdir(parents=True, exist_ok=True)
    router = Path(args.router)

    stripped = out / "stripped.kicad_pcb"
    run([sys.executable, ROOT / "bench/strip_tracks.py",
         "--board", args.board, "--output", stripped, "--origin", "auto"])
    # KiCad 5 files do not store a filled polygon; the router can only treat a
    # pour as a target when its fill is in the file.  Refilling once (the same
    # thing KiCad does when it opens the board) bakes it.  A v10 board already
    # has filled_polygon data and skips this.
    if not args.no_refill:
        # kicad-cli refills and saves in one non-interactive step.  The pcbnew
        # Python script can block on a legacy-zone dialog on some machines.
        run([sys.executable, ROOT / "bench/make_project.py",
             "--output", stripped.with_suffix(".kicad_pro")])
        run([KICAD_CLI, "pcb", "drc", "--refill-zones", "--save-board",
             "--format", "json", "--output", out / "refill_drc.json", stripped])

    fan = [] if args.no_fanout else FANOUT
    # Signals are additive: every measured board (s17, bare 4-layer, Hades, the
    # STM32 reference) is equal or better without ripping, and it is faster.
    # GND still benefits from ripping (STM32 0 vs 3 opens), so only the signal
    # phases get `--no-rip`.
    sig = route(router, stripped, out / "signals.kicad_pcb", out / "signals.json",
                "signals", ["--net-order", ",".join(ORDER), "--no-rip"] + SCHEDULE + fan,
                400)
    print(f"signals: {sig['open_before_total']} -> {sig['open_after_total']} open, "
          f"{sig['seconds']:.3f} s")
    gnd = route(router, out / "signals.kicad_pcb", out / "gnd.kicad_pcb",
                out / "gnd.json", "gnd", SCHEDULE + fan, 400)
    print(f"gnd: {gnd['open_before_total']} -> {gnd['open_after_total']} open, "
          f"{gnd['seconds']:.3f} s")

    board = out / "gnd.kicad_pcb"
    report, refilled = drc(out, board, "gnd")
    print(f"drc: {len(report['unconnected_items'])} unconnected, "
          f"{len(report['violations'])} violations")

    # The router's zone snapshot is the fill from *before* its own copper.  A
    # refill can cut a pour around a late track/via and leave a one-layer via
    # dangling; KiCad's DRC sees that, the router could not.  Now that the fill
    # is real, run a prune-only pass over the refilled board.  It removes only
    # pieces that keep every pad-to-pad cluster count unchanged, so it cannot
    # open a net; accept it only when the DRC agrees.
    pruned_board = out / "pruned.kicad_pcb"
    pruned_json = out / "pruned.json"
    route(router, refilled, pruned_board, pruned_json, "signals",
          ["--passes", "0", "--no-stitch", "--cycles", "1"], 60)
    if pruned_board.is_file():
        pruned_report, pruned_refilled = drc(out, pruned_board, "pruned")
        before = (len(report["unconnected_items"]), len(report["violations"]))
        after = (len(pruned_report["unconnected_items"]), len(pruned_report["violations"]))
        if after <= before:
            print(f"post-refill prune: {before[0]}/{before[1]} -> "
                  f"{after[0]}/{after[1]} (kept)")
            report, refilled = pruned_report, pruned_refilled
        else:
            print(f"post-refill prune: {before[0]}/{before[1]} -> "
                  f"{after[0]}/{after[1]} (rejected)")
    best = (len(report["unconnected_items"]), len(report["violations"]), refilled, report)

    for r in range(args.close_rounds):
        nets = unconnected_nets(report)
        if not nets:
            break
        print(f"closing round {r + 1}: {len(nets)} net(s)")
        close = route(router, refilled, out / f"close{r + 1}_s.kicad_pcb",
                      out / f"close{r + 1}_s.json", "signals",
                      ["--nets", ",".join(nets), "--no-rip"] + SCHEDULE + fan, 300)
        g2 = route(router, out / f"close{r + 1}_s.kicad_pcb",
                   out / f"close{r + 1}_g.kicad_pcb", out / f"close{r + 1}_g.json",
                   "gnd", ["--no-rip"] + SCHEDULE + fan, 300)
        print(f"  close signals: {close['open_before_total']} -> "
              f"{close['open_after_total']}, gnd: {g2['open_before_total']} -> "
              f"{g2['open_after_total']}")
        report, refilled = drc(out, out / f"close{r + 1}_g.kicad_pcb", f"close{r + 1}_g")
        print(f"  drc: {len(report['unconnected_items'])} unconnected, "
              f"{len(report['violations'])} violations")
        cand = (len(report["unconnected_items"]), len(report["violations"]),
                refilled, report)
        if cand[:2] < best[:2]:
            best = cand
        else:
            # A round that does not improve the DRC must not feed the next one.
            print("  keeping the previous best board")
            refilled, report = best[2], best[3]

    refilled, report = best[2], best[3]
    final = out / "final.kicad_pcb"
    shutil.copy2(refilled, final)
    # DRC used a project next to the board; keep it so a manual DRC on the
    # artifact uses the same netclass instead of KiCad's 0.2 mm default.
    pro = refilled.with_suffix(".kicad_pro")
    if pro.is_file():
        shutil.copy2(pro, final.with_suffix(".kicad_pro"))
    (out / "final_drc.json").write_text(json.dumps(report, indent=1),
                                        encoding="utf-8")
    print(f"final: {final} ({len(report['unconnected_items'])} unconnected)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
