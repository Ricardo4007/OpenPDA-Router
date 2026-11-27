"""Representative local N32 profile-generation workload."""

from pathlib import Path
import subprocess
import sys

from stage5_n32 import COPPER, NPTH, ROOT, RULES, isolation, net_of


def main(router, output):
    fixture = ROOT / "tests/n32/N32-Control-RevF/N32-Control.kicad_pcb"
    raw = fixture.read_bytes()
    output.mkdir(parents=True, exist_ok=True)

    def route(label, data, nets, width, grid, *extra):
        source = output / f"{label}-input.kicad_pcb"
        source.write_bytes(data)
        cmd = [router, "--board", source, "--output", output / f"{label}.kicad_pcb",
               "--report", output / f"{label}.json", "--nets", nets, "--no-rip", "--no-prune",
               "--no-stitch", "--threads", "1", "--batch", "1", "--track-width", width,
               "--grid", grid, "--via-cost", "85", *RULES, *NPTH, "--time-budget", "180", *extra]
        subprocess.run(cmd, check=True, timeout=220)

    netlist = ("/PB1", "/ADC3_P", "/ADC3_N", "/ADC4_P", "/ADC4_N")
    route("signals", COPPER.sub(lambda m: b"" if net_of(m[0]) in netlist else m[0], raw),
          ",".join(netlist), ".18", ".05", "--passes", "3")
    route("swclk-auto", isolation(raw, "/SWCLK", False), "/SWCLK", ".16", ".05", "--auto-refine")
    route("connected", isolation(raw, "/PB1", False), "/PB1", ".18", ".05",
          "--passes", "0", "--plan-connected", "--plan-rounds", "1",
          "--plan-candidates", "3", "--plan-time", "120", "--protect-last-outlet")
    plan = output / "measure.plan"
    plan.write_text("via-length 1.60\npath pb1 0 J4.8 U1.15\n", encoding="utf-8")
    subprocess.run([router, "--board", output / "signals-input.kicad_pcb", "--repair-group", plan,
                    "--group-report", output / "metrics.json", *RULES, *NPTH],
                   check=False, timeout=220)


if __name__ == "__main__":
    main(Path(sys.argv[1]), Path(sys.argv[2]))
