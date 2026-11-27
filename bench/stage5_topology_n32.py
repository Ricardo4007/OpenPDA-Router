"""Compare the two global planners on copied N32 Layout projects."""

import argparse
import json
import os
from pathlib import Path
import shutil

from stage5_n32 import (
    COPPER, NPTH, ROOT, RULES, by_uuid, copy_project, drc, load, net_of, require, run, sha,
)


def probe(args, seed, out, nets, grid, width, extra=(), label="probe"):
    report = out / f"{seed.stem}-{label}.json"
    run([args.router, "--board", seed, "--topology-probe", report, "--nets", ",".join(nets),
         "--grid", grid, "--track-width", width, *RULES, *NPTH, *extra])
    return load(report)


def compare(args, out, project, seed, nets, grid, width, rounds, extra=(), allowed=(), victims=()):
    source = seed.read_bytes()
    original = by_uuid(source)
    control = copy_project(project, out / "control")
    shutil.copy2(seed, control)
    baseline = drc(args.kicad, control)
    results = {"seed_drc": baseline, "seed_sha256": sha(source)}
    for label, method in (("legacy", "--plan"), ("topology", "--plan-topology"),
                          ("repeat", "--plan-topology")):
        board = copy_project(project, out / label)
        report = board.with_name("route.json")
        run([args.router, "--board", seed, "--output", board, "--report", report, "--passes", "0",
             "--no-stitch", "--no-prune", "--threads", "1", "--nets", ",".join(nets),
             "--grid", grid, "--track-width", width, "--via-cost", "85", method,
             "--plan-rounds", str(rounds), "--plan-candidates", "8", "--plan-lambda", ".2",
             "--plan-time", "55", *RULES, *NPTH, *extra])
        raw = board.read_bytes()
        candidate = by_uuid(raw)
        require(all(candidate.get(uid) == item for uid, item in original.items() if uid not in allowed),
                f"{out.name}/{label}: existing copper changed outside the allowance")
        require(all(net_of(item) in (*nets, *victims) or uid in original for uid, item in candidate.items()),
                f"{out.name}/{label}: added copper outside the routing scope")
        checks = drc(args.kicad, board)
        require(checks["opens"] <= baseline["opens"] and checks["parity"] <= baseline["parity"] and
                all(n <= baseline["violations"].get(kind, 0) for kind, n in checks["violations"].items()),
                f"{out.name}/{label}: KiCad quality regression")
        data = load(report)
        results[label] = {"drc": checks, "output_sha256": sha(raw),
                          "opens": [data["open_before_total"], data["open_after_total"]],
                          "plan": data["plan"], "topology": data.get("topology")}
    require(results["topology"]["output_sha256"] == results["repeat"]["output_sha256"] and
            results["topology"]["topology"] == results["repeat"]["topology"],
            f"{out.name}: topology replay changed the output or counters")
    require(source == seed.read_bytes(), f"{out.name}: planner changed the seed")
    return results


def check_priority(args, out, project, seed):
    results = {}
    nets = ("/PB1", "/SWCLK")
    for first, other in (nets, nets[::-1]):
        board = copy_project(project, out / first[1:])
        report = board.with_name("route.json")
        run([args.router, "--board", seed, "--output", board, "--report", report, "--passes", "0",
             "--no-stitch", "--no-prune", "--no-rip", "--threads", "1", "--nets", ",".join(nets),
             "--net-order", first, "--plan-topology", "--plan-nets", "1", "--plan-candidates", "8",
             "--grid", ".025", "--track-width", ".16", "--via-cost", "85", *RULES, *NPTH])
        data = load(report)
        checks = drc(args.kicad, board)
        require(data["open_after"] == {other: 1} and
                checks == {"opens": 1, "parity": 0, "violations": {}},
                f"{first}: the planner did not process the priority net first")
        results[first] = {"open_after": data["open_after"], "drc": checks}
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--router", type=Path, default=ROOT / "build/openpda-route.exe")
    parser.add_argument("--kicad-home", type=Path,
                        default=Path(os.environ.get("KICAD_HOME", "D:/ProgramFiles/KiCad10")))
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    args.router = args.router.resolve()
    args.kicad = args.kicad_home.resolve() / "bin/kicad-cli.exe"
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=False)
    rev_f = ROOT / "tests/n32/N32-Control-RevF"
    rev_d = ROOT / "tests/n32/N32-Control-RevD"
    raw = (rev_f / "N32-Control.kicad_pcb").read_bytes()
    results = {"router_sha256": sha(args.router.read_bytes()), "rev_f_sha256": sha(raw),
               "kicad_version": run([args.kicad, "version"]).stdout.strip(), "cases": {}}

    all_adc = tuple(f"/ADC{channel}_{polarity}" for channel in range(1, 5) for polarity in "NP")
    for label, nets, grid, width, rounds, remaining, gain in (
        ("pb1-swclk", ("/PB1", "/SWCLK"), ".025", ".16", 4, 0, 2),
        ("pb1-adc3", ("/ADC3_N", "/ADC3_P", "/PB1"), ".05", ".18", 4, 0, 2),
        ("adc3-adc4", ("/ADC3_N", "/ADC3_P", "/ADC4_N", "/ADC4_P"), ".05", ".18", 4, 1, 3),
        ("adc1-adc4-pb1", (*all_adc, "/PB1"), ".05", ".18", 5, 2, 6),
        ("adc1-adc4-pb1-swclk", (*all_adc, "/PB1", "/SWCLK"), ".025", ".16", 5, 0, 10),
    ):
        seed = out / (label + ".kicad_pcb")
        seed.write_bytes(COPPER.sub(lambda m: b"" if net_of(m[0]) in nets else m[0], raw))
        data = compare(args, out / label, rev_f, seed, nets, grid, width, rounds, ["--no-rip"])
        after = data["topology"]["drc"]["opens"]
        require(after <= remaining and data["legacy"]["drc"]["opens"] - after >= gain and
                data["topology"]["topology"]["refined_candidates"] > 0 and
                data["topology"]["topology"]["proven_optimal_solves"] > 0,
                f"{label}: expected a verified topology improvement")
        data["probe"] = probe(args, seed, out, nets, grid, width, ["--no-rip"])
        results["cases"][label] = data
        if label == "pb1-swclk":
            results["priority"] = check_priority(args, out / "priority", rev_f, seed)

    seed = out / "d1.kicad_pcb"
    seed.write_bytes((rev_d / "stage5-d1-before.kicad_pcb").read_bytes())
    historical = by_uuid((rev_d / "stage5-d1-closed-signals.kicad_pcb").read_bytes())
    allowed = [uid for uid, item in by_uuid(seed.read_bytes()).items()
               if uid not in historical and net_of(item) in {"/IN1_N", "/IN2_N"}]
    nets = ("/IN1_N", "/IN1_P")
    locked = probe(args, seed, out, nets, ".05", ".18", ["--no-rip"], label="protected")
    rip = probe(args, seed, out, nets, ".05", ".18",
                ["--rip-signals", "--rip-nets", "/IN2_P,/IN2_N"], label="authorised")
    require({p["class"] for p in locked["connections"]} == {"WALLED"} and
            {p["class"] for p in rip["connections"]} == {"CONGESTION"},
            "D1 fixed-only reconstruction should distinguish the two authorisation policies")
    capped = probe(args, seed, out, nets, ".05", ".18", ["--topology-max-cells", "1"], label="capped")
    require({p["class"] for p in capped["connections"]} == {"BUDGET"}, "D1 cap should yield BUDGET")
    run([args.router, "--board", seed, "--topology-probe", seed], allowed=(2,))
    require(seed.read_bytes() == (rev_d / "stage5-d1-before.kicad_pcb").read_bytes(),
            "read-only probe changed D1")
    data = compare(args, out / "d1", rev_d, seed, nets, ".025", ".18", 4,
                   ["--rip-signals", "--rip-nets", "/IN2_N", "--edit-copper", ",".join(allowed)],
                   allowed, ("/IN2_N",))
    data.update(protected_probe=locked, authorised_probe=rip, capped_probe=capped)
    results["cases"]["d1"] = data
    require((rev_f / "N32-Control.kicad_pcb").read_bytes() == raw, "N32 source fixture changed")
    (out / "summary.json").write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(out / "summary.json")


if __name__ == "__main__":
    main()
