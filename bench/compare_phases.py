"""Interleave exact-output CPU benchmarks on the two pinned performance boards."""

import argparse
import json
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
from time import perf_counter

import hades_route as hades
from perf_bench import DEFAULT_ROUTER, HADES, REPO, STM32, sha256

PHASES = ("stm32_signals", "stm32_gnd", "hades_signals", "hades_gnd")
INPUTS = {
    STM32: "ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E",
    HADES: "7265FC8B3A9F1D244AAEB9A458F27F0B586F7F758EF02F9084EEC0352CC5D26C",
}


def comparable(report):
    ignored = {"board", "output", "seconds", "field_seconds", "precompute_seconds",
               "wasted_field_seconds", "stages"}
    result = {k: v for k, v in report.items() if k not in ignored}
    for k in ("plan", "topology"):
        if k in result:
            result[k] = {key: value for key, value in result[k].items() if key != "seconds"}
    return result


def route(exe, phase, source, directory, focused=False, layer_costs=(), *, unfocused=False):
    board, scope = phase.split("_")
    target = directory / f"{phase}.kicad_pcb"
    report = directory / f"{phase}.json"
    flags = []
    if focused:
        flags.append("--focused-field")
    elif unfocused:
        flags.append("--no-focused-field")
    for cost in layer_costs:
        flags.extend(["--layer-cost", cost])
    if board == "hades":
        if scope == "signals":
            flags += ["--net-order", ",".join(hades.ORDER), "--no-rip"]
        flags += hades.SCHEDULE + hades.FANOUT + hades.RULES
    cmd = [exe, "--board", source, "--phase", scope, "--output", target,
           "--report", report, "--time-budget", "400", "--quiet", *flags]
    with (directory / f"{phase}.log").open("wb") as log:
        start = perf_counter()
        subprocess.run(cmd, check=True, timeout=420, stdout=log, stderr=subprocess.STDOUT)
        elapsed = perf_counter() - start
    info = json.loads(report.read_text(encoding="utf-8"))
    return target, info, elapsed


def benchmark(binaries, out, rounds, focused_candidates=(), layer_costs=(), unfocused_candidates=()):
    for path, expected in INPUTS.items():
        if sha256(path) != expected:
            raise ValueError(f"Unexpected fixture SHA-256 for {path}")
    out.mkdir(parents=True, exist_ok=False)
    reference = out / "reference"
    reference.mkdir()
    stripped = reference / "stripped.kicad_pcb"
    subprocess.run([sys.executable, REPO / "bench/strip_tracks.py", "--board", HADES,
                    "--output", stripped, "--origin", "auto"], check=True)
    seeds = {"stm32_signals": STM32, "hades_signals": stripped}
    expected = {}
    for phase in PHASES:
        board, info, _ = route(binaries["baseline"], phase, seeds[phase], reference,
                               layer_costs=layer_costs)
        expected[phase] = sha256(board), comparable(info)
        if phase.endswith("_signals"):
            seeds[phase.replace("_signals", "_gnd")] = board

    names = list(binaries)
    metadata = {
        "binaries": {k: {"path": str(p), "sha256": sha256(p)} for k, p in binaries.items()},
        "input_sha256": {k: sha256(p) for k, p in seeds.items()},
        "reference_sha256": {p: pair[0] for p, pair in expected.items()},
        "focused_candidates": sorted(focused_candidates),
        "unfocused_candidates": sorted(unfocused_candidates),
        "layer_costs": list(layer_costs),
    }
    (out / "inputs.json").write_text(json.dumps(metadata, indent=2), encoding="utf-8")
    samples = []
    with (out / "samples.jsonl").open("x", encoding="utf-8") as stream:
        for index in range(rounds):
            # Rotate start positions and reverse every other block to distribute drift.
            offset = (index // 2) % len(names)
            order = names[offset:] + names[:offset]
            if index % 2:
                order.reverse()
            for phase in PHASES:
                for name in order:
                    directory = out / f"round-{index + 1}" / name
                    directory.mkdir(parents=True, exist_ok=True)
                    focused = name in focused_candidates
                    unfocused = name in unfocused_candidates
                    target, report, process_s = route(binaries[name], phase, seeds[phase], directory,
                                                      focused, layer_costs, unfocused=unfocused)
                    wanted_hash, wanted = expected[phase]
                    actual = comparable(report)
                    differences = sorted(k for k in wanted.keys() | actual.keys()
                                         if wanted.get(k) != actual.get(k))
                    if (focused or unfocused) and "field_relaxations" in differences:
                        differences.remove("field_relaxations")
                    actual_hash = sha256(target)
                    sample = {"round": index + 1, "phase": phase, "candidate": name,
                              "router_s": report["seconds"], "process_s": process_s,
                              "field_worker_s": report["field_seconds"], "sha256": actual_hash,
                              "field_relaxations": report["field_relaxations"],
                              "mismatched_report_keys": differences}
                    samples.append(sample)
                    stream.write(json.dumps(sample) + "\n")
                    stream.flush()
                    if actual_hash != wanted_hash or differences:
                        raise ValueError(f"Exactness failure in {directory}, {phase}: "
                                         f"board {actual_hash}, differing fields {differences}")
                    print(f"{index+1} {phase} {name} {report['seconds']:.4f}s", flush=True)

    summary = {}
    for name in names[1:]:
        paired = {}
        for phase in PHASES:
            data = [x for x in samples if x["phase"] == phase]
            controls = [x for x in data if x["candidate"] == "baseline"]
            candidates = [x for x in data if x["candidate"] == name]
            speedups = [a["router_s"] / b["router_s"] for a, b in zip(controls, candidates)]
            paired[phase] = {"median_speedup": median(speedups), "paired_speedups": speedups,
                             "baseline_median_s": median(x["router_s"] for x in controls),
                             "candidate_median_s": median(x["router_s"] for x in candidates),
                             "median_process_speedup": median(a["process_s"] / b["process_s"]
                                                              for a, b in zip(controls, candidates))}
        totals = {"router_s": [], "process_s": []}
        for n in range(1, rounds + 1):
            series = [x for x in samples if x["round"] == n]
            for metric, values in totals.items():
                values.append(sum(x[metric] for x in series if x["candidate"] == "baseline") /
                              sum(x[metric] for x in series if x["candidate"] == name))
        summary[name] = {"phases": paired, "paired_total_speedups": totals["router_s"],
                         "median_total_speedup": median(totals["router_s"]),
                         "median_total_process_speedup": median(totals["process_s"])}
    (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    return summary


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--baseline", type=Path, default=DEFAULT_ROUTER)
    ap.add_argument("--candidate", nargs=2, action="append", required=True, metavar=("NAME", "EXE"))
    ap.add_argument("--focused-candidate", action="append", default=[], metavar="NAME",
                    help="enable --focused-field for this candidate and compare all outcome counters")
    ap.add_argument("--unfocused-candidate", action="append", default=[], metavar="NAME",
                    help="pass --no-focused-field to this candidate and compare all outcome counters")
    ap.add_argument("--out-dir", required=True, type=Path)
    ap.add_argument("--rounds", default=3, type=int)
    ap.add_argument("--layer-cost", action="append", default=[], metavar="LAYER=N",
                    help="apply the same planar cost to every binary, including the reference")
    args = ap.parse_args()
    if args.rounds < 1:
        ap.error("--rounds must be positive")
    binaries = {"baseline": args.baseline.resolve()}
    for name, filename in args.candidate:
        if name.lower() in {k.lower() for k in binaries} or not re.fullmatch(r"[a-zA-Z0-9_-]+", name):
            ap.error(f"invalid or repeated candidate name {name!r}")
        binaries[name] = Path(filename).resolve()
    for path in binaries.values():
        if not path.is_file():
            ap.error(f"missing executable {path}")
    focused, unfocused = set(args.focused_candidate), set(args.unfocused_candidate)
    if (focused | unfocused) - (binaries.keys() - {"baseline"}):
        ap.error("field mode must name an existing --candidate")
    if focused & unfocused:
        ap.error("choose one field mode per candidate")
    results = benchmark(binaries, args.out_dir.resolve(), args.rounds, args.focused_candidate,
                        args.layer_cost, args.unfocused_candidate)
    for name, data in results.items():
        print(f"{name}: {data['median_total_speedup']:.3f}x four-phase median paired speedup")


if __name__ == "__main__":
    main()
