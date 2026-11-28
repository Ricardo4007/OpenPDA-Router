"""Replay the remaining memo checks on local N32 project copies."""

import argparse
import json
from pathlib import Path
import shutil
import sys
from types import SimpleNamespace

from perf_bench import kicad_home
from routing_genetic import search
from stage5_n32 import (
    ADC, COPPER, NPTH, PATHS, ROOT, RULES, copy_project, drc, isolation, load, net_of, require,
    route_case, run, sha,
)


CLEAN = {"opens": 0, "parity": 0, "violations": {}}
PA12_VIA = "91787b28-1d0a-4720-b030-ad5fdff0f33c"
SWCLK_SLOT = "254c1ccc-d720-47a3-895d-3c3ec82af684"
# These roles follow the direct GND traces of C7/C8 and D1/D2 on Rev F.
VIA_PURPOSES = {
    "decoupling-return": ["53367f4c-74b9-4d8a-8379-57b67d151ff0",
                          "981db9b3-1966-4f41-950e-5bc8cc50a4db",
                          "16f4ff88-f96e-4ebe-a23c-0cab771817ff"],
    "interface-discharge": ["360426b3-d125-4d7b-8a44-acbaeb8536ed",
                             "7d356274-c90e-435f-af2f-f05ebe827abe"],
}


def drop_object(board, uuid):
    import pcbnew

    pcb = pcbnew.LoadBoard(str(board))
    matches = [item for item in pcb.GetTracks() if item.m_Uuid.AsString() == uuid]
    require(len(matches) == 1, f"probe copper UUID not unique: {uuid}")
    pcb.Remove(matches[0])
    pcbnew.SaveBoard(str(board), pcb)


def plane_stitches(board):
    import pcbnew as k

    pcb = k.LoadBoard(str(board))
    ground = [item for item in pcb.GetTracks() if item.GetNetname() == "GND"]
    anchors = [item for item in ground if item.GetClass() != "PCB_VIA"]
    anchors += [pad for footprint in pcb.GetFootprints() for pad in footprint.Pads()
                if pad.GetNetname() == "GND"]
    pours = [zone for zone in pcb.Zones() if zone.GetNetname() == "GND" and not zone.GetIsRuleArea()]
    result = []
    known = {uuid for group in VIA_PURPOSES.values() for uuid in group}
    for via in ground:
        uid = via.m_Uuid.AsString()
        if via.GetClass() != "PCB_VIA" or uid in known:
            continue
        at = via.GetPosition()
        if all(via.IsOnLayer(layer) and any(zone.HitTestFilledArea(layer, at) for zone in pours)
               and not any(anchor.IsOnLayer(layer) and anchor.HitTest(at, via.GetWidth(layer) // 2)
                           for anchor in anchors)
               for layer in (k.F_Cu, k.B_Cu)):
            result.append(uid)
    print(json.dumps(sorted(result)))


def measure(args, source, label, remove=None):
    board = copy_project(args.project, args.out_dir / label)
    shutil.copy2(source, board)
    if remove:
        run([args.kicad.with_name("python.exe"), Path(__file__).resolve(), "drop-object", board, remove])
    checks = drc(args.kicad, board, save=True)
    plan = board.with_name("measurement.plan")
    report = board.with_name("measurement.json")
    plan.write_text("via-length 1.60\npath pb1 0 J4.8 U1.15\nreference-plane GND B.Cu\n"
                    "return-corridor pb1 pb1 J4.14 U1.16 12 F.Cu,B.Cu\n",
                    encoding="utf-8")
    run([args.router, "--board", board, "--repair-group", plan, "--group-report", report, *RULES, *NPTH])
    result = load(report)
    return {"removed_uuid": remove, "drc": checks, "half_width_mm": result["return_corridors"]["pb1"]["half_width_mm"],
            "projection_gap_mm": result["reference_plane"]["paths"]["pb1"]["uncovered_mm"],
            "bottlenecks": result["return_corridors"]["pb1"]["bottlenecks"]}


def ground_metrics(args, source):
    plan = args.out_dir / "via-purpose.plan"
    worker = run([args.kicad.with_name("python.exe"), Path(__file__).resolve(), "plane-stitches", source])
    purposes = {**VIA_PURPOSES, "plane-stitching": json.loads(worker.stdout)}
    require(purposes["plane-stitching"], "no GND barrel joins both fills without a pad or trace")
    plan.write_text("".join(f"ground-via-purpose {role} {uid}\n"
                            for role, uuids in purposes.items() for uid in uuids),
                    encoding="utf-8")
    report = args.out_dir / "occupancy.json"
    run([args.router, "--board", source, "--repair-group", plan, "--group-report", report, *RULES, *NPTH])
    data = load(report)
    for role, uuids in purposes.items():
        require(data["ground_via_purposes"][role] == {"before": len(uuids), "after": len(uuids)}, role)
    require(sum(role["after"] for role in data["ground_via_purposes"].values()) ==
            data["occupancy"]["ground"]["after_vias"], "ground via counts do not balance")
    for group in data["occupancy"].values():
        require(0 <= group["after_longest_bottom_path_mm"] <= group["after_bottom_mm"] + 1e-6,
                "invalid continuous bottom path length")
    return {"occupancy": data["occupancy"], "ground_via_purposes": data["ground_via_purposes"],
            "annotations": purposes}


def genetic_path_gate(args, source):
    results = {}
    paths = "\n".join(line for line in PATHS.splitlines() if line.strip() != "scan")
    for label, cap, accepted in (("within", 1.0, True), ("over", .10, False)):
        out = args.out_dir / f"genetic-{label}"
        out.mkdir()
        plan = out / "constraints.plan"
        plan.write_text(paths + f"\nspread CH2-PN .50 ch2P ch2N\nspread ADC-8 {cap} {ADC}\n",
                        encoding="utf-8")
        profile = SimpleNamespace(project=args.project, board=source, router=args.router, kicad=args.kicad,
                                  out_dir=out, seed=37, population=2, generations=1, seconds=8)
        result = search(profile, {"nets": ["/PB1"], "path_plan": str(plan)})
        (out / "summary.json").write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
        winner = result["winner"]
        require(winner["drc"] == CLEAN and winner["accepted"] == accepted and
                winner["path_gate"]["accepted"] == accepted, "incorrect genetic path gating")
        results[label] = winner
    return results


def outlet_ranking(args, raw):
    board = copy_project(args.project, args.out_dir / "outlet-ranking")
    seed, report = board.with_name("seed.kicad_pcb"), board.with_name("route.json")
    nets = ("/PB1", "/SWCLK")
    seed.write_bytes(COPPER.sub(lambda m: b"" if net_of(m[0]) in nets else m[0], raw))
    run([args.router, "--board", seed, "--output", board, "--report", report, "--nets", ",".join(nets),
         "--net-order", "/PB1", "--plan-nets", "1", "--plan-connected", "--protect-last-outlet",
         "--passes", "0", "--no-rip", "--no-prune", "--no-stitch", "--threads", "1",
         "--grid", ".025", "--track-width", ".16", "--via-cost", "85", *RULES, *NPTH])
    data = load(report)
    checks = drc(args.kicad, board)
    require(data["open_after"] == {"/SWCLK": 1} and checks == {**CLEAN, "opens": 1},
            "outlet ranking failed the N32 priority or KiCad gate")
    require(data["plan"]["cegar"] >= 2, "outlet ranking needs multiple candidate trials")
    return {"drc": checks, "topology": data["topology"], "trials": data["plan"]["cegar"]}


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "drop-object":
        drop_object(Path(sys.argv[2]), sys.argv[3])
        return
    if len(sys.argv) == 3 and sys.argv[1] == "plane-stitches":
        plane_stitches(Path(sys.argv[2]))
        return
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--router", type=Path, default=ROOT / "build/openpda-route.exe")
    parser.add_argument("--kicad", type=Path)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    args.kicad = args.kicad or kicad_home() / "bin/kicad-cli.exe"
    args.router, args.out_dir = args.router.resolve(), args.out_dir.resolve()
    args.out_dir.mkdir(parents=True, exist_ok=False)
    args.project = ROOT / "tests/n32/N32-Control-RevF"
    source = args.project / "N32-Control.kicad_pcb"
    raw = source.read_bytes()
    cases = {
        "baseline": measure(args, source, "return-baseline"),
        "drop_pa12_via": measure(args, source, "return-drop-pa12-via", PA12_VIA),
        "drop_swclk_segment": measure(args, source, "return-drop-swclk-segment", SWCLK_SLOT),
    }
    require(cases["baseline"]["drc"] == CLEAN, "PB1 return baseline has a native KiCad issue")
    require(cases["drop_pa12_via"]["half_width_mm"] + .15 < cases["baseline"]["half_width_mm"],
            "the PA12 via should affect the minimax geometric return corridor")
    require(cases["drop_swclk_segment"]["projection_gap_mm"] + .5 < cases["baseline"]["projection_gap_mm"],
            "the SWCLK slot should affect projected coverage")
    require(all(cases[name]["drc"]["opens"] > 0 for name in ("drop_pa12_via", "drop_swclk_segment")),
            "isolated removal should be a diagnostic result only")
    alternate = route_case(args, isolation(raw, "/PA12", False), args.out_dir, "pa12-rerouted", "/PA12",
                           ".025", ".18", [*NPTH, "--layer-cost", "B.Cu=2"])
    require(alternate["drc"] == CLEAN, "PA12 alternative has a native KiCad issue")
    cases["legal_pa12_alternate"] = measure(
        args, args.out_dir / "pa12-rerouted" / "N32-Control.kicad_pcb", "return-legal-pa12"
    )
    require(cases["legal_pa12_alternate"]["drc"] == CLEAN, "PA12 alternative changed on refill")
    report = {"router_sha256": sha(args.router.read_bytes()), "input_sha256": sha(raw),
              "return_perturbations": cases, "metrics": ground_metrics(args, source),
              "genetic_path_gate": genetic_path_gate(args, source), "outlet_ranking": outlet_ranking(args, raw)}
    require(source.read_bytes() == raw, "original N32 fixture was modified")
    path = args.out_dir / "summary.json"
    path.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(path)


if __name__ == "__main__":
    main()
