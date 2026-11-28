"""Run the Stage 5 closeout gates on copies of the N32 Layout project."""

import argparse
import json
from pathlib import Path
import shutil

from perf_bench import kicad_home
from routing_genetic import counts_fit, search
from stage5_n32 import (
    COPPER, NPTH, ROOT, RULES, by_uuid, copy_project, drc, isolation, load, net_of, require, run, sha,
)


CLEAN = {"opens": 0, "violations": {}, "parity": 0}


def check_auto_refine(args, raw):
    target = copy_project(args.project, args.out_dir / "automatic-window")
    source = target.with_name("seed.kicad_pcb")
    source.write_bytes(isolation(raw, "/SWCLK", False))
    report = target.with_name("route.json")
    run([args.router, "--board", source, "--output", target, "--report", report, "--auto-refine",
         "--nets", "/SWCLK", "--no-rip", "--grid", ".05", "--via-cost", "85", "--track-width", ".16",
         *RULES, *NPTH])
    data = load(report)
    data["drc"] = drc(args.kicad, target)
    require(data["drc"] == CLEAN and data["automatic_window"] and data["seams"],
            "automatic SWCLK window failed native verification")
    require(by_uuid(source.read_bytes(), "/SWCLK") == by_uuid(target.read_bytes(), "/SWCLK"),
            "automatic refinement touched unselected copper")
    return data


def check_fitted_reuse(args, source_board):
    target = copy_project(args.project, args.out_dir / "fitted-reuse")
    source = target.with_name("seed.kicad_pcb")
    source.write_bytes(isolation(source_board.read_bytes(), "/ADC3_N", True))
    plan = target.with_name("reuse.plan")
    report = target.with_name("reuse.json")
    plan.write_text("via-length 1.60\npath source 0 U1.10 R36.2\n", encoding="utf-8")
    run([args.router, "--board", source_board, "--repair-group", plan, "--group-report", report,
         *RULES, *NPTH])
    trail = " ".join(load(report)["paths"]["source"]["before_copper"])
    plan.write_text(f"via-length 1.60\npath target 0 U1.11 R35.2\n"
                    f"reuse-fit R0 .25 U1.10 U1.11 R36.2 R35.2 {trail}\n", encoding="utf-8")
    run([args.router, "--board", source, "--repair-group", plan, "--group-report", report,
         "--output", target, "--nets", "/ADC3_N", "--no-rip", "--grid", ".025", "--track-width", ".16",
         "--via-cost", "85", "--threads", "1", *RULES, *NPTH])
    result = load(report)
    result["drc"] = drc(args.kicad, target)
    require(result["fitted_template_pieces"] > 0 and result["drc"] == CLEAN,
            "ADC3 fitted reuse did not preserve template copper and close the real path")
    require(by_uuid(source.read_bytes(), "/ADC3_N") == by_uuid(target.read_bytes(), "/ADC3_N"),
            "ADC3 fitted reuse touched other nets")
    return result


def candidate_ab(args, raw):
    nets = tuple(f"/ADC{i}_{p}" for i in (3, 4) for p in "PN")
    control = copy_project(args.project, args.out_dir / "candidate-control")
    seed = control.with_name("seed.kicad_pcb")
    seed.write_bytes(COPPER.sub(lambda m: b"" if net_of(m[0]) in nets else m[0], raw))
    data = {}
    for label, flag in (("whole_board", "--plan-no-corridor"), ("portal", "--plan-corridor-only")):
        report = control.with_name(f"{label}.json")
        run([args.router, "--board", seed, "--output", control, "--report", report, "--plan-connected",
             flag, "--plan-cegar", "0", "--plan-candidates", "4", "--passes", "0", "--threads", "1",
             "--no-rip", "--no-stitch", "--no-prune", "--nets", ",".join(nets), "--track-width", ".18",
             "--grid", ".05", "--via-cost", "85", *RULES, *NPTH])
        record = load(report)
        require(seed.read_bytes() == control.read_bytes(), "candidate-only gate committed changes")
        data[label] = {**record["topology"], "candidates": record["plan"]["candidates"],
                       "conflicts": record["plan"]["conflicts"]}
    a, b = data["whole_board"], data["portal"]
    data["same_candidate_counts"] = (a["candidates"], a["cross_net_candidate_pairs"]) == (
        b["candidates"], b["cross_net_candidate_pairs"])
    base = a["conflicts"]
    data["conflict_reduction"] = (base - b["conflicts"]) / base if base else None
    data["coverage"] = b["pairs_with_three_candidates"] / b["examined_pairs"]
    require(data["coverage"] >= .5, "M1 failed on N32 ADC3/ADC4")
    require(data["same_candidate_counts"] and data["conflict_reduction"] is not None and
            data["conflict_reduction"] >= .30, "M2 failed at equal N32 candidate counts")
    return data


def check_d1(args):
    project = args.rev_d
    source = project / "stage5-d1-before.kicad_pcb"
    original = by_uuid(source.read_bytes())
    manual = by_uuid((project / "stage5-d1-closed-signals.kicad_pcb").read_bytes())
    allow = [uid for uid, block in original.items()
             if uid not in manual and net_of(block) in {"/IN1_N", "/IN2_N"}]
    control = copy_project(project, args.out_dir / "d1-input")
    shutil.copy2(source, control)
    baseline = drc(args.kicad, control)
    results = {}
    for label, width, seeds in (
        ("d1-automatic", ".18", ""),
        ("d1-escape-search", ".16", "escape-via D1.6 E .65 .95 .025\nescape-via D1.4 W .65 .95 .025\n"),
    ):
        target = copy_project(project, args.out_dir / label)
        plan = target.with_name("joint.plan")
        report = target.with_name("joint.json")
        plan.write_text("auto-reroute\ncorridor board-edge RECT:30,24,51,37\n"
                        "corridor tight-entry RECT:36,25,49,37\n" + seeds, encoding="utf-8")
        rc = run([args.router, "--board", source, "--repair-group", plan, "--group-report", report,
                  "--output", target, "--nets", "/IN1_N,/IN1_P", "--rip-nets", "/IN2_N", "--edit-copper",
                  ",".join(allow), "--no-rip", "--net-order", "/IN2_N,/IN1_P,/IN1_N", "--threads", "1",
                  "--grid", ".025", "--track-width", width, "--via-cost", "85", *RULES, *NPTH], allowed=(0, 3))
        record = load(report)
        if rc.returncode:
            results[label] = {"accepted": False, "errors": record["errors"]}
            continue
        checks = drc(args.kicad, target)
        objects = by_uuid(target.read_bytes())
        require(all(objects.get(uid) == piece for uid, piece in original.items() if uid not in allow),
                "D1 automatic reroute touched unauthorised copper")
        results[label] = {"accepted": counts_fit(checks, baseline), "drc": checks,
                          "escape_vias": record.get("escape_vias", []),
                          "trial_count": len(record["corridor_trials"])}
    accepted = [record["drc"]["opens"] for record in results.values() if record["accepted"]]
    require(accepted and min(accepted) < baseline["opens"], "D1 automatic reroute failed the comparative gate")
    require(results["d1-escape-search"]["accepted"], "D1 escape search produced no admissible intermediate")
    intermediate = args.out_dir / "d1-escape-search" / "N32-Control.kicad_pcb"
    target = copy_project(project, args.out_dir / "d1-topology-close")
    report = target.with_name("route.json")
    run([args.router, "--board", intermediate, "--output", target, "--report", report,
         "--nets", "/IN1_P,/IN1_N", "--no-rip", "--no-prune", "--grid", ".025", "--track-width", ".16",
         "--via-cost", "85", "--threads", "1", *RULES, *NPTH, "--time-budget", "8",
         "--plan-connected", "--plan-time", "5"])
    checks = drc(args.kicad, target)
    routed = load(report)
    require(routed["open_after_total"] == 0 and checks["opens"] == baseline["opens"] - 2 and
            counts_fit(checks, baseline), "D1 two-stage repair did not close both target connections")
    retained = by_uuid(target.read_bytes())
    require(all(retained.get(uid) == piece for uid, piece in original.items() if uid not in allow),
            "D1 topology finish touched unauthorised copper")
    return {"before": baseline, "after": checks, "trials": results, "target_opens": routed["open_after_total"],
            "topology_finish": routed["topology"]}


def check_genetic(args, raw):
    out = args.out_dir / "genetic"
    out.mkdir()
    seed = out / "seed.kicad_pcb"
    nets = ("/PB1", "/SWCLK", "/ADC3_N")
    seed.write_bytes(COPPER.sub(lambda m: b"" if net_of(m[0]) in nets else m[0], raw))
    pb0 = next(uid for uid, piece in by_uuid(raw).items()
               if net_of(piece) == "/PB0" and piece.startswith(b"\t(segment"))
    config = {"nets": nets, "grid": ".025", "width": ".16",
              "channels": {"/PB1": [{"layers": "F.Cu,B.Cu", "region": "RECT:0,0,72,45"}],
                           "/SWCLK": [{"layers": "F.Cu"}]},
              "repairs": [{"nets": ["/PB0"], "uids": [pb0]}]}
    args.board = seed
    args.out_dir = out
    args.population, args.generations, args.seconds, args.seed = 6, 3, 5, 37
    data = search(args, config)
    hashes = {data["input_sha256"]}
    reports = {}
    for trial in data["trials"]:
        if "output_sha256" not in trial:
            continue
        digest = trial["output_sha256"]
        hashes.add(digest)
        report = (out / f"trial-{trial['trial']:04d}" / "drc.json").read_bytes()
        require(reports.setdefault(digest, report) == report, "reused KiCad report differs")
    require(data["drc_runs"] == len(hashes) and data["drc_reused"] > 0,
            "genetic replay did not reuse identical boards within the project")
    require(data["winner"]["accepted"] and data["winner"]["drc"] == CLEAN and
            len(data["trials"]) > args.population and any(any(run["genome"]["channels"])
                                                         for run in data["trials"]) and
            any(run.get("removed_authorised", 0) for run in data["trials"]),
            "genetic search did not explore multiple generations and channel choices")
    (out / "summary.json").write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    return {key: data[key] for key in ("baseline", "winner", "generations")}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--router", type=Path, default=ROOT / "build/openpda-route.exe")
    parser.add_argument("--kicad", type=Path)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    args.kicad = args.kicad or kicad_home() / "bin/kicad-cli.exe"
    args.out_dir.mkdir(parents=True, exist_ok=False)
    out = args.out_dir
    args.project = ROOT / "tests/n32/N32-Control-RevF"
    args.rev_d = ROOT / "tests/n32/N32-Control-RevD"
    source = args.project / "N32-Control.kicad_pcb"
    raw = source.read_bytes()
    report = {"router_sha256": sha(args.router.read_bytes()), "input_sha256": sha(raw),
              "automatic_refinement": check_auto_refine(args, raw), "fitted_reuse": check_fitted_reuse(args, source),
              "candidate_ab": candidate_ab(args, raw), "d1": check_d1(args), "genetic": check_genetic(args, raw)}
    require(source.read_bytes() == raw, "Rev F fixture changed")
    path = out / "summary.json"
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
