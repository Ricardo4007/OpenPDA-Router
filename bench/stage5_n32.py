"""Replay Stage 5 using the local N32 layout and KiCad project rules."""

import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import subprocess
import time
import uuid

ROOT = Path(__file__).resolve().parents[1]
COPPER = re.compile(rb"^\t\((segment|via)\r?\n.*?^\t\)", re.M | re.S)
FILL = re.compile(rb"^\t\t\(filled_polygon\r?\n.*?^\t\t\)\r?\n", re.M | re.S)
UUID = re.compile(rb'\(uuid "([^"]+)"\)')
NET = re.compile(rb'\(net "([^"]+)"\)')
POINT = re.compile(rb"\((?:start|end|at) ([-.\d]+) ([-.\d]+)\)")
RULES = ["--clearance", ".157", "--edge-clearance", ".35", "--via-diameter", ".60",
         "--via-drill", ".30", "--hole-to-hole", ".25", "--time-budget", "45", "--quiet"]
NPTH = ["--copper-to-hole", ".25"]
LOCAL_SWCLK = "RECT:20,2,34.5,17.5"
REPLAY_SHA = {
    "stage5-d1-before.kicad_pcb": "ff6a7f12d103d5e5ebdb8e0705113388c85c25fc1ab3d245a696663aec7ed486",
    "stage5-d1-closed-signals.kicad_pcb": "9ac28ef0780ad6d48616f423ccf460b3159840a507f16b437141a2e0d16478db",
}
PATHS = """\
via-length 1.60
scan
path ch2P 3.30 J5.3 R203.1 R203.2 U3.10 U3.8 R26.1 R26.2 U1.8
path ch2N 3.30 J5.4 R207.1 R207.2 U3.12 U3.14 R25.1 R25.2 U1.9
path adc1P 1.65 U3.1 R16.1 R16.2 U1.6
path adc1N 1.65 U3.7 R15.1 R15.2 U1.7
path adc2P 1.65 U3.8 R26.1 R26.2 U1.8
path adc2N 1.65 U3.14 R25.1 R25.2 U1.9
path adc3P 1.65 U4.1 R36.1 R36.2 U1.10
path adc3N 1.65 U4.7 R35.1 R35.2 U1.11
path adc4P 1.65 U4.8 R46.1 R46.2 U1.12
path adc4N 1.65 U4.14 R45.1 R45.2 U1.13
"""
ADC = "adc1P adc1N adc2P adc2N adc3P adc3N adc4P adc4N"


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(data):
    return hashlib.sha256(data).hexdigest()


def run(command, allowed=(0,)):
    result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8",
                            errors="replace", timeout=120)
    require(result.returncode in allowed, f"{command!r} exited {result.returncode}\n{result.stderr}")
    return result


def load(path):
    return json.loads(path.read_text(encoding="utf-8"))


def copy_project(project, dest):
    dest.mkdir(parents=True, exist_ok=True)
    for entry in ("N32-Control.kicad_pro", "N32-Control.kicad_sch", "Control.kicad_sym",
                  "fp-lib-table", "sym-lib-table"):
        shutil.copy2(project / entry, dest / entry)
    shutil.copytree(project / "Control.pretty", dest / "Control.pretty", dirs_exist_ok=True)
    return dest / "N32-Control.kicad_pcb"


def net_of(text):
    field = NET.search(text)
    return field[1].decode() if field else ""


def by_uuid(data, omit=None):
    result = {}
    for match in COPPER.finditer(data):
        block = match[0]
        if net_of(block) != omit:
            result[UUID.search(block)[1].decode()] = block
    return result


def isolation(data, net, filled):
    stripped = COPPER.sub(lambda match: b"" if net_of(match[0]) == net else match[0], data)
    require(stripped != data, f"fixture has no {net} tracks to remove")
    return stripped if filled else FILL.sub(b"", stripped)


def copper_stats(data, net):
    lengths = Counter()
    for match in COPPER.finditer(data):
        if net_of(match[0]) != net:
            continue
        if match[1] == b"via":
            lengths["vias"] += 1
        else:
            points = [tuple(map(float, p)) for p in POINT.findall(match[0])]
            layer = "B.Cu" if b'(layer "B.Cu")' in match[0] else "F.Cu"
            lengths[layer] += math.dist(*points)
    return dict(lengths)


def drc(kicad, board, save=False):
    report = board.with_name("drc.json")
    run([kicad, "pcb", "drc", "--refill-zones", "--schematic-parity", "--format", "json",
         *(["--save-board"] if save else []), "-o", report, board])
    raw = load(report)
    return {"opens": len(raw["unconnected_items"]),
            "parity": len(raw["schematic_parity"]),
            "violations": dict(Counter(v["type"] for v in raw["violations"]))}


def route_case(args, source, out, label, net, grid, width, extra=(), prune=False):
    board = copy_project(args.project, out / label)
    seed = board.with_name("seed.kicad_pcb")
    seed.write_bytes(source)
    report = board.with_name("router.json")
    start = time.perf_counter()
    run([args.router, "--board", seed, "--output", board, "--report", report, "--nets", net,
         "--grid", grid, "--track-width", width, "--via-cost", "85", "--no-rip", "--no-stitch",
         "--threads", "1", "--batch", "1", *RULES, *extra, *([] if prune else ["--no-prune"])])
    wall = time.perf_counter() - start
    route = load(report)
    result = board.read_bytes()
    require(by_uuid(source, net) == by_uuid(result, net), f"{label}: foreign copper changed")
    report = {"router_opens": route["open_after_total"], "settled": route["field_relaxations"],
              "search_s": route["field_seconds"], "wall_s": wall, "input_sha256": sha(source),
              "output_sha256": sha(result), "copper": copper_stats(result, net),
              "drc": drc(args.kicad, board)}
    return report


def probe(args, board, prefix, net, target, source, grid, width, extra=()):
    before = board.read_bytes()
    run([args.router, "--board", board, "--field-probe", prefix, "--nets", net,
         "--field-target", target, "--field-source", source, "--grid", grid, "--track-width", width,
         "--no-rip", "--via-cost", "85", *RULES, *NPTH, *extra])
    manifest = load(prefix.with_suffix(".json"))
    require(manifest["input_sha256"] == sha(before) and board.read_bytes() == before,
            f"{prefix}: probe changed the input or did not preserve its fingerprint")
    for layer in manifest["layers"]:
        png = prefix.parent / layer["png"]
        with png.open("rb") as image:
            header = image.read(24)
        require(header[:8] == b"\x89PNG\r\n\x1a\n", f"{png}: invalid PNG header")
        require(int.from_bytes(header[16:20], "big") == manifest["width"] and
                int.from_bytes(header[20:24], "big") == manifest["height"], f"{png}: wrong dimensions")
        if "cells" in layer:
            require((prefix.parent / layer["cells"]).stat().st_size ==
                    6 * manifest["width"] * manifest["height"], f"{prefix}: wrong raw-cell length")
    return manifest


def via_at(copper, net, point):
    matches = [uid for uid, block in copper.items()
               if block.startswith(b"\t(via") and net_of(block) == net
               and tuple(map(float, POINT.search(block).groups())) == point]
    require(len(matches) == 1, f"expected one via on {net} at {point}")
    return matches[0]


def repair_case(args, out, label, source, vias=(), pair=.5, adc=1.0, accepted=False, preserve=""):
    board = copy_project(args.project, out / label)
    report = board.with_name("group.json")
    config = board.with_name("group.plan")
    config.write_text(PATHS + f"spread CH2-PN {pair} ch2P ch2N\nspread ADC-8 {adc} {ADC}\n"
                      + (f"preserve {preserve}\n" if preserve else "")
                      + "".join(f"lift {v}\n" for v in vias), encoding="utf-8")
    require(not board.exists(), f"output already exists: {board}")
    run([args.router, "--board", source, "--repair-group", config, "--group-report", report,
         "--output", board, *RULES, *NPTH], allowed=(0,) if accepted else (3,))
    data = load(report)
    require(data["accepted"] is accepted and board.is_file() == accepted, f"{label}: bad commit outcome")
    if accepted:
        data["drc"] = drc(args.kicad, board)
        require(data["drc"] == {"opens": 0, "violations": {}, "parity": 0},
                f"{label}: KiCad rejected candidate")
    return data


def reference_plane(args, out, label, source):
    board = copy_project(args.project, out / label)
    shutil.copy2(source, board)
    drc(args.kicad, board, save=True)
    config = board.with_name("plane.plan")
    config.write_text(PATHS + "reference-plane GND B.Cu\n", encoding="utf-8")
    report = board.with_name("plane.json")
    run([args.router, "--board", board, "--repair-group", config, "--group-report", report, *RULES])
    data = load(report)["reference_plane"]
    require(data["status"] == "measured" and data["paths"]["adc3P"]["measured_mm"] > 0,
            f"{label}: could not measure projection against refilled GND")
    return {name: info["uncovered_mm"] for name, info in data["paths"].items()}


def run_d1(args, out):
    root = args.rev_d
    files = {name: root / name for name in REPLAY_SHA}
    for name, path in files.items():
        require(sha(path.read_bytes()) == REPLAY_SHA[name], f"wrong historical D1 fixture {path}")
    before, closed = files.values()
    old_copper, new_copper = by_uuid(before.read_bytes()), by_uuid(closed.read_bytes())
    retired = {uid for uid, block in old_copper.items()
               if uid not in new_copper and net_of(block) in {"/IN1_N", "/IN2_N"}}
    result = {}
    for polarity, target, start in (("p", "R103.1", "D1.1"), ("n", "R107.1", "D1.6")):
        diagnostic = []
        for label, board in (("before", before), ("closed", closed)):
            diagnostic.append(probe(args, board, out / f"d1-{polarity}-{label}", f"/IN1_{polarity.upper()}",
                                    target, start, ".05", ".18", ["--field-window", "34,29,52,37"]))
        failed, passed = diagnostic
        require(failed["search"]["source_cost"] is None and failed["search"]["frontier_cells"] > 0,
                f"D1 {polarity}: failed connection needs a visible frontier")
        require(passed["search"]["source_cost"] == 0, f"D1 {polarity}: completed cluster not found")
        hits = [b for b in failed["blockers"] if b["uuid"] in retired]
        result[polarity] = {"frontier_cells": failed["search"]["frontier_cells"],
                            "identified_changed_entry_objects": hits,
                            "after_cost": passed["search"]["source_cost"]}
    require(result["n"]["identified_changed_entry_objects"], "D1 report missed the changed /IN2_N entry")
    return result


def mixed_swclk(args, out, seed, full, fewer=False):
    board = copy_project(args.project, out / ("swclk-fewer-turns" if fewer else "swclk-mixed"))
    report = board.with_name("mixed.json")
    run([args.router, "--board", seed, "--output", board, "--report", report,
         "--nets", "/SWCLK", "--mixed-window", "26,14,31,19", "--grid", ".05",
         "--track-width", ".16", "--via-cost", "85", "--no-rip",
         *(["--fewest-turns"] if fewer else []), *RULES, *NPTH])
    result = load(report)
    require(result["status"] == "found" and result["seams"], "SWCLK did not cross a grid interface")
    for x, y, layer in result["seams"]:
        x0, y0, x1, y1 = result["window_nm"]
        require(x % 50000 == 0 and y % 50000 == 0 and
                (x in {x0, x1} or y in {y0, y1}) and layer in {"F.Cu", "B.Cu"}, "invalid SWCLK interface")
    result["drc"] = drc(args.kicad, board)
    result["copper"] = copper_stats(board.read_bytes(), "/SWCLK")
    require(result["drc"] == {"opens": 0, "violations": {}, "parity": 0}, "mixed SWCLK failed KiCad")
    require(result["fine_settled"] + result["coarse_settled"] < full["settled"],
            "mixed SWCLK did not reduce search work")
    require(result["via_cost"] == 85 * result["copper"]["vias"], "mixed interface double-charged a via")
    return result


def d1_repair(args, out, diagnosis):
    source = args.rev_d / "stage5-d1-before.kicad_pcb"
    control = copy_project(args.rev_d, out / "d1-repair-control")
    shutil.copy2(source, control)
    baseline = drc(args.kicad, control)
    old = by_uuid(source.read_bytes())
    fixed = by_uuid((args.rev_d / "stage5-d1-closed-signals.kicad_pcb").read_bytes())
    allowed = [uid for uid, item in old.items()
               if uid not in fixed and net_of(item) in {"/IN1_N", "/IN2_N"}]
    hit = diagnosis["n"]["identified_changed_entry_objects"][0]
    require(hit["affected_pads"] and hit["lost_pad_pairs"] > 0,
            "D1 diagnosis missed the pad pairs disconnected by the authorised cut")

    # Split a straight blocker's file representation without changing its
    # geometric centreline. The physical branch length and impact must agree.
    block_id = hit["uuid"]
    block = old[block_id]
    a,b = [tuple(map(float, p)) for p in POINT.findall(block)]
    mid = [(x+y)/2 for x,y in zip(a,b)]
    a_text = re.search(rb"\(start [^)]*\)",block)[0]
    b_text = re.search(rb"\(end [^)]*\)",block)[0]
    mid_xy = f"{mid[0]:.6f} {mid[1]:.6f}".encode()
    left = block.replace(b_text,b"(end "+mid_xy+b")")
    right_id = str(uuid.uuid5(uuid.NAMESPACE_URL, block_id))
    right = block.replace(a_text,b"(start "+mid_xy+b")").replace(block_id.encode(),right_id.encode())
    split = out / "d1-split.kicad_pcb"
    split.write_bytes(source.read_bytes().replace(block,left+b"\n"+right,1))
    diagnostic = probe(args, split, out/"d1-split-field", "/IN1_N", "R107.1", "D1.6", ".05", ".18",
                       ["--field-window","34,29,52,37"])
    same_branch = [b for b in diagnostic["blockers"] if b["uuid"] in {block_id,right_id}]
    require(same_branch and all(abs(hit["branch_mm"] - b["branch_mm"]) < 1e-6 and
            abs(hit["branch_price"] - b["branch_price"]) < 1e-6 and
            b["affected_pads"] == hit["affected_pads"] and b["lost_pad_pairs"] == hit["lost_pad_pairs"]
            for b in same_branch), "splitting a D1 branch changed its price or cut impact")

    board = copy_project(args.rev_d, out / "d1-joint-repair")
    plan = board.with_name("joint.plan")
    plan.write_text("".join(f"reroute {v}\n" for v in allowed) + "connect /IN1_P\n"
                    "corridor board-edge RECT:30,24,51,37\n"
                    "corridor tight-entry RECT:36,25,49,37\n", encoding="utf-8")
    report = board.with_name("joint.json")
    run([args.router, "--board", source, "--repair-group", plan, "--group-report", report,
         "--output", board, "--nets", "/IN1_N,/IN1_P", "--rip-nets", "/IN2_N",
         "--edit-copper", ",".join(allowed), "--no-rip", "--net-order", "/IN2_N,/IN1_P,/IN1_N",
         "--grid", ".025", "--track-width", ".18", "--via-cost", "85", *RULES, *NPTH])
    result = load(report)
    after = by_uuid(board.read_bytes())
    require(all(after.get(k) == v for k,v in old.items() if k not in allowed),
            "D1 joint repair changed protected copper")
    result["drc_before"] = baseline
    result["drc_after"] = drc(args.kicad, board)
    require(result["drc_after"]["opens"] < baseline["opens"] and
            result["drc_after"]["parity"] <= baseline["parity"] and
            all(count <= baseline["violations"].get(kind, 0)
                for kind,count in result["drc_after"]["violations"].items()),
            "D1 joint repair did not pass the comparative KiCad gate")
    result["split_impact"] = {"branch_mm": hit["branch_mm"], "branch_price": hit["branch_price"],
                              "pads": hit["affected_pads"],
                              "lost_pairs": hit["lost_pad_pairs"]}
    return result


def line_intersection(a,b,c,d):
    (x,y),(u,v) = (b[0]-a[0],b[1]-a[1]),(d[0]-c[0],d[1]-c[1])
    det = x*v-y*u
    if abs(det) < 1e-12:
        return None
    gap = (c[0]-a[0],c[1]-a[1])
    left, right = (gap[0]*v-gap[1]*u)/det, (gap[0]*y-gap[1]*x)/det
    return right if 0 <= left <= 1 and 0 < right < 1 else None


def crossing_cases(args, out, source, short_bridges):
    objects = by_uuid(source.read_bytes())
    tracks = {u:(net_of(b),tuple(tuple(map(float,p)) for p in POINT.findall(b)),
                 b'(layer "B.Cu")' in b)
              for u,b in objects.items() if b.startswith(b"\t(segment")}
    baseline = copy_project(args.project,out/"crossing-baseline")
    shutil.copy2(source,baseline)
    baseline_drc = drc(args.kicad,baseline)
    results = []
    for record in short_bridges:
        via,net = record["via"],record["net"]
        point = tuple(map(float, POINT.search(objects[via]).groups()))
        branch = []
        used = set()
        while True:
            choices = [(u,ends) for u,(name,ends,back) in tracks.items()
                       if name == net and back and u not in used and point in ends]
            if len(choices) != 1:
                break
            u,ends = choices[0]
            used.add(u)
            branch.append(ends)
            point = ends[1] if point == ends[0] else ends[0]
        crossing = {}
        for u,(name,ends,back) in tracks.items():
            if name == net or back:
                continue
            ts = [t for a,b in branch if (t := line_intersection(a,b,*ends)) is not None]
            if ts:
                crossing[u] = (min(ts),max(ts))
        if len({tracks[u][0] for u in crossing}) != 1:
            continue
        detail = {"bridge": via, "net": net, "blocking_net": tracks[next(iter(crossing))][0], "trials": []}
        results.append(detail)
        if len(crossing) != 1:
            detail["trials"].append({"status":"several_front_segments"})
            continue
        (u,(left,right)), = crossing.items()
        span = math.dist(*tracks[u][1])
        target = copy_project(args.project,out/f"swap-{len(results):02d}")
        for margin in (.55,.70,1.00,.85,1.2,.45):
            a,b = left*span-margin,right*span+margin
            if not (0 < a < b < span):
                continue
            plan = target.with_name("swap.plan")
            plan.write_text(PATHS + f"spread CH2-PN .50 ch2P ch2N\nspread ADC-8 1.0 {ADC}\n"
                            f"lift {via}\nunderpass {u} {a:.6f} {b:.6f}\n", encoding="utf-8")
            report = target.with_name("swap.json")
            trial = run([args.router, "--board", source, "--output", target, "--repair-group", plan,
                         "--group-report", report, "--group-comparison",
                         "--nets", net, "--rip-nets", tracks[u][0], *RULES, *NPTH], allowed=(0,3))
            data = load(report)
            detail["trials"].append({"margin_mm": margin, "errors": data["errors"]})
            if trial.returncode:
                continue
            checks = drc(args.kicad,target)
            detail["trials"][-1]["drc"] = checks
            if checks == baseline_drc:
                detail["accepted"] = True
                detail["metrics"] = data["occupancy"]
                detail["reference"] = reference_plane(args,out,f"swap-plane-{len(results):02d}",target)
                break
        if not detail["trials"]:
            detail["trials"].append({"status":"insufficient_span_for_two_vias"})
    return {"baseline_drc": baseline_drc,
            "checked": len(results), "viable": sum(bool(r.get("accepted")) for r in results),
            "cases": results}


def pb1_return(args, out, works):
    result = {}
    for name,source in works:
        target = copy_project(args.project,out/f"pb1-plane-{name}")
        shutil.copy2(source,target)
        drc(args.kicad,target,save=True)
        plan = target.with_name("return.plan")
        plan.write_text("via-length 1.60\npath pb1 0 J4.8 U1.15\nreference-plane GND B.Cu\n"
                        "return-corridor pb1 pb1 J4.14 U1.16 12 F.Cu,B.Cu\n",encoding="utf-8")
        report = target.with_name("return.json")
        run([args.router,"--board",target,"--repair-group",plan,"--group-report",report,*RULES,*NPTH])
        data = load(report)
        result[name] = {"corridor":data["return_corridors"]["pb1"],
                        "uncovered_mm":data["reference_plane"]["paths"]["pb1"]["uncovered_mm"]}
    return result


def repeated_channel(args, out, source):
    prepared = out / "reuse-adc3-seed.kicad_pcb"
    prepared.write_bytes(isolation(source.read_bytes(), "/ADC3_N", True))
    measure = out / "reuse-source.plan"
    measure.write_text("via-length 1.60\npath leg 0 R36.2 U1.10\n", encoding="utf-8")
    report = out / "reuse-source.json"
    run([args.router, "--board", source, "--repair-group", measure, "--group-report", report, *RULES, *NPTH])
    before = load(report)["paths"]["leg"]
    uids = " ".join(before["before_copper"])
    result = {"baseline_length_mm": before["before_mm"], "attempts": {}}
    for transform in ("MX", "MY", "MD", "MA", "R0", "R90", "R180", "R270"):
        plan = out / f"reuse-{transform}.plan"
        plan.write_text(f"via-length 1.60\nreuse {transform} R36.2 R35.2 U1.10 U1.11 {uids}\n",
                        encoding="utf-8")
        board = copy_project(args.project, out / f"reuse-{transform}")
        log = board.with_name("reuse.json")
        rc = run([args.router, "--board", prepared, "--repair-group", plan, "--group-report", log,
                  "--output", board, "--nets", "/ADC3_N", *RULES, *NPTH], allowed=(0,3))
        test = load(log)
        require(test["accepted"] == (rc.returncode == 0) and board.exists() == test["accepted"],
                "reuse broke the group transaction")
        result["attempts"][transform] = test["errors"] if rc.returncode else drc(args.kicad, board)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--project", type=Path, default=ROOT / "tests/n32/N32-Control-RevF")
    parser.add_argument("--rev-d", type=Path, default=ROOT / "tests/n32/N32-Control-RevD")
    parser.add_argument("--router", type=Path, default=ROOT / "build/openpda-route.exe")
    parser.add_argument("--kicad-home", type=Path, default=Path(os.environ.get("KICAD_HOME", "D:/ProgramFiles/KiCad10")))
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()
    args.project, args.rev_d, args.router = (p.resolve() for p in (args.project, args.rev_d, args.router))
    args.kicad = args.kicad_home.resolve() / "bin/kicad-cli.exe"
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)
    source = args.project / "N32-Control.kicad_pcb"
    raw = source.read_bytes()
    full = sha(raw)
    clean = {"opens": 0, "violations": {}, "parity": 0}
    summary = {"input_sha256": full, "router_sha256": sha(args.router.read_bytes()),
               "kicad_version": run([args.kicad, "version"]).stdout.strip(),
               "pb1_baseline": copper_stats(raw, "/PB1")}
    for fill in (True, False):
        label = "pb1-keep-fill" if fill else "pb1-clear-fill"
        data = isolation(raw, "/PB1", fill)
        summary[label] = route_case(args, data, out, label, "/PB1", ".05", ".18", NPTH, prune=True)
        require(summary[label]["drc"] == clean, f"{label}: KiCad did not accept the PB1 route")
    data = isolation(raw, "/PB1", False)
    summary["pb1-bottom-cost-3"] = route_case(args, data, out, "pb1-bottom-cost-3", "/PB1", ".05", ".18",
                                              [*NPTH, "--layer-cost", "B.Cu=3"])
    summary["pb1-bottom-cost-7-control"] = route_case(args, data, out, "pb1-bottom-cost-7-control",
                                                      "/PB1", ".05", ".18", ["--layer-cost", "B.Cu=7"])
    control_drc = load(out / "pb1-bottom-cost-7-control" / "drc.json")
    require(len(control_drc["violations"]) == 2 and
            all(v["type"] == "hole_clearance" and "0.2492" in v["description"] and
                any("SW1" in item["description"] for item in v["items"])
                for v in control_drc["violations"]), "PB1 control did not reproduce the two SW1 violations")
    summary["pb1-bottom-cost-7"] = route_case(args, data, out, "pb1-bottom-cost-7", "/PB1", ".05", ".18",
                                              [*NPTH, "--layer-cost", "B.Cu=7"])
    require(summary["pb1-bottom-cost-7"]["drc"] == clean, "PB1 copper-to-hole replay failed KiCad")

    data = isolation(raw, "/SWCLK", False)
    seed = out / "SWCLK-seed.kicad_pcb"
    seed.write_bytes(data)
    run([args.router, "--board", seed, "--output", out / "must-not-exist.kicad_pcb", "--field-probe",
         out / "invalid-probe", "--nets", "/SWCLK", "--field-target", "J2.5"], allowed=(2,))
    require(not (out / "must-not-exist.kicad_pcb").exists(), "read-only probe wrote a board")
    alias = out / "probe-alias-F.Cu.png"
    os.link(seed, alias)
    try:
        run([args.router, "--board", seed, "--field-probe", out / "probe-alias", "--nets", "/SWCLK",
             "--field-target", "J2.5"], allowed=(2,))
        require(seed.read_bytes() == data, "probe damaged the input through a hard link")
    finally:
        alias.unlink()
    for grid, label in ((".05", "swclk-coarse"), (".025", "swclk-full-fine")):
        result = probe(args, seed, out / f"{label}-field", "/SWCLK", "J2.5", "U1.24", grid, ".16",
                       ["--field-raw", "--field-max-cost", "12000"])
        summary[label] = route_case(args, data, out, label, "/SWCLK", grid, ".16", NPTH)
        summary[label]["field_source_cost"] = result["search"]["source_cost"]
    summary["swclk-local-fine"] = route_case(args, data, out, "swclk-local-fine", "/SWCLK", ".025", ".16",
                                             [*NPTH, "--region", LOCAL_SWCLK])
    require(summary["swclk-coarse"]["router_opens"] == 1 and
            summary["swclk-coarse"]["field_source_cost"] is None, "SWCLK coarse baseline changed")
    for label in ("swclk-full-fine", "swclk-local-fine"):
        require(summary[label]["drc"] == clean and summary[label]["router_opens"] == 0,
                f"{label} failed native KiCad closure")
    require(summary["swclk-local-fine"]["settled"] < summary["swclk-full-fine"]["settled"],
            "local fine search did not reduce work")

    summary["swclk-mixed"] = mixed_swclk(args, out, seed, summary["swclk-full-fine"])
    summary["swclk-fewer-turns"] = mixed_swclk(args, out, seed, summary["swclk-full-fine"], fewer=True)
    plain, fewer = summary["swclk-mixed"], summary["swclk-fewer-turns"]
    require(fewer["track_cost"] == plain["track_cost"] and fewer["via_cost"] == plain["via_cost"]
            and fewer["turns"] <= plain["turns"], "equal-cost traceback changed the search objective")

    copper = by_uuid(raw)
    in2p = via_at(copper, "/IN2_P", (47.12, 25.72))
    adc_pair = (via_at(copper, "/ADC3_P", (53.75, 17.125)), via_at(copper, "/ADC3_N", (37.375, 14.125)))
    summary["in2p-rejected"] = repair_case(args, out, "in2p-rejected", source, (in2p,))
    require("spread exceeds limit: CH2-PN" in summary["in2p-rejected"]["errors"], "IN2_P length guard missed")
    summary["adc3-rejected"] = repair_case(args, out, "adc3-rejected", source, adc_pair)
    require("spread exceeds limit: ADC-8" in summary["adc3-rejected"]["errors"], "ADC-8 spread guard missed")
    summary["adc3-looser-test-limit"] = repair_case(args, out, "adc3-looser-test-limit", source, adc_pair,
                                                   adc=4.0, accepted=True)
    summary["protected-path"] = repair_case(args, out, "protected-path", source, adc_pair, adc=4.0,
                                            preserve="adc3P")
    require(any(e.startswith("protected object") for e in summary["protected-path"]["errors"]),
            "pad path protection missed a UUID")
    summary["adc3-plane-comparison"] = {
        "original": reference_plane(args, out, "plane-original", source),
        "candidate": reference_plane(args, out, "plane-adc3",
                                     out / "adc3-looser-test-limit" / source.name),
    }
    summary["d1"] = run_d1(args, out)
    summary["d1-joint"] = d1_repair(args, out, summary["d1"])
    summary["crossing-swaps"] = crossing_cases(args, out, source,
                                               summary["in2p-rejected"]["short_bridges"])
    summary["pb1-return"] = pb1_return(args, out, [
        ("original", source),
        ("one-via", out / "pb1-keep-fill" / source.name),
        ("shorter-back", out / "pb1-bottom-cost-7" / source.name),
    ])
    summary["repeated-channel"] = repeated_channel(args, out, source)
    require(sha(source.read_bytes()) == full, "N32 fixture was modified")
    (out / "summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(out / "summary.json")


if __name__ == "__main__":
    main()
