"""Search N32 routing orders, channel assignments and authorised repair sets."""

import argparse
from collections import Counter
from dataclasses import asdict, dataclass
import json
from pathlib import Path
import random
import shutil

from perf_bench import kicad_home
from stage5_n32 import NPTH, ROOT, RULES, by_uuid, copy_project, drc, load, net_of, run, sha


@dataclass(frozen=True, order=True)
class Genome:
    order: tuple
    channels: tuple
    repair: int


def mutate(genome, rng, choices, repair_count):
    order = list(genome.order)
    channels = list(genome.channels)
    move = rng.randrange(3 if repair_count > 1 else 2)
    if move == 0 and len(order) > 1:
        a, b = rng.sample(range(len(order)), 2)
        order[a], order[b] = order[b], order[a]
    elif move == 1:
        index = rng.randrange(len(channels))
        channels[index] = rng.randrange(choices[index])
    repair = rng.randrange(repair_count) if move == 2 else genome.repair
    return Genome(tuple(order), tuple(channels), repair)


def cross(a, b, rng):
    width = len(a.order)
    cut = rng.randrange(width + 1)
    prefix = a.order[:cut]
    order = prefix + tuple(value for value in b.order if value not in prefix)
    return Genome(order, tuple(rng.choice(pair) for pair in zip(a.channels, b.channels)),
                  rng.choice((a.repair, b.repair)))


def counts_fit(got, reference):
    return (got["opens"] <= reference["opens"] and got["parity"] <= reference["parity"]
            and all(count <= reference["violations"].get(kind, 0)
                    for kind, count in got["violations"].items()))


def prepare_path_plan(path, destination):
    text = path.read_text(encoding="utf-8-sig")
    directives = {words[0] for line in text.splitlines()
                  if (words := line.partition("#")[0].split())}
    if directives - {"via-length", "path", "spread"} or not {"via-length", "path"} <= directives:
        raise ValueError("path_plan requires a read-only path measurement plan with optional spread limits")
    destination.write_text(text, encoding="utf-8")


def search(args, config):
    rng = random.Random(args.seed)
    nets = tuple(config["nets"])
    if not nets or not all(isinstance(net, str) and net for net in nets) or len(nets) != len(set(nets)):
        raise ValueError("nets must contain distinct nonempty net names")
    # Index zero keeps the given board rules for the network.
    channels = [({}, *config.get("channels", {}).get(net, ())) for net in nets]
    for alternatives in channels:
        for channel in alternatives:
            if channel.keys() - {"region", "layers"} or any(not isinstance(v, str) for v in channel.values()):
                raise ValueError("channel options may contain string region and layers fields")
    repairs = [None, *config.get("repairs", ())]
    source = args.board.read_bytes()
    original = by_uuid(source)
    for repair in repairs[1:]:
        edits = repair["uids"]
        if not edits or any(uid not in original or net_of(original[uid]) not in repair["nets"] for uid in edits):
            raise ValueError("every authorised repair UUID must be on one of its declared nets")

    baseline = copy_project(args.project, args.out_dir / "input")
    shutil.copy2(args.board, baseline)
    reference = drc(args.kicad, baseline)
    # All trials in this search copy this project snapshot and use one KiCad
    # invocation configuration. Keep the native report for each trial.
    drc_by_board = {sha(source): (reference, baseline.with_name("drc.json"))}
    drc_reused = 0
    path_plan = None
    if path_name := config.get("path_plan"):
        path_plan = (args.out_dir / "path_gate.plan").resolve()
        prepare_path_plan(Path(path_name), path_plan)
    first = Genome(tuple(range(len(nets))), (0,) * len(nets), 0)
    population = [first]
    if len(repairs) > 1:
        population.append(Genome(first.order, first.channels, 1))
    evaluations = {}
    history = []

    def evaluate(genome):
        nonlocal drc_reused
        if genome in evaluations:
            return evaluations[genome]
        trial = len(evaluations) + 1
        board = copy_project(baseline.parent, args.out_dir / f"trial-{trial:04d}")
        report = board.with_name("router.json")
        region = []
        layers = []
        for net, index, options in zip(nets, genome.channels, channels):
            option = options[index]
            if "region" in option:
                region += ["--net-region", f"{net}={option['region']}"]
            if "layers" in option:
                layers += ["--net-layers", f"{net}={option['layers']}"]
        repair = repairs[genome.repair]
        mode = ["--report", report, "--no-rip"]
        authorised = set()
        if repair:
            authorised = set(repair["uids"])
            plan = board.with_name("joint.plan")
            plan.write_text("auto-reroute\n", encoding="utf-8")
            mode = ["--repair-group", plan, "--group-report", report, "--no-rip",
                    "--rip-nets", ",".join(repair["nets"]), "--edit-copper", ",".join(sorted(authorised))]
        cmd = [args.router, "--board", args.board, "--output", board, *mode,
               "--net-order", ",".join(nets[i] for i in genome.order), "--nets", ",".join(nets),
               "--threads", "1", "--batch", "1", "--no-stitch", "--no-prune",
               "--grid", str(config.get("grid", ".05")), "--track-width", str(config.get("width", ".18")),
               "--via-cost", str(config.get("via_cost", 85)), *RULES, *NPTH,
               "--time-budget", str(args.seconds), *region, *layers]
        process = run(cmd, allowed=(0, 3))
        entry = {"genome": asdict(genome), "trial": trial, "accepted": False}
        if process.returncode == 0:
            raw = board.read_bytes()
            objects = by_uuid(raw)
            kept = all(objects.get(uid) == piece for uid, piece in original.items() if uid not in authorised)
            scope = set(nets) | set(repair["nets"] if repair else ())
            in_scope = all(uid in original or net_of(piece) in scope for uid, piece in objects.items())
            board_hash = sha(raw)
            drc_report = board.with_name("drc.json")
            if board_hash in drc_by_board:
                checks, previous_report = drc_by_board[board_hash]
                shutil.copy2(previous_report, drc_report)
                drc_reused += 1
            else:
                checks = drc(args.kicad, board)
                drc_by_board[board_hash] = (checks, drc_report)
            paths_ok = True
            if path_plan is not None:
                path_report = board.with_name("path_gate.json")
                path_run = run([args.router, "--board", board, "--repair-group", path_plan,
                                "--group-report", path_report, *RULES, *NPTH], allowed=(0, 3))
                path_data = load(path_report)
                paths_ok = path_run.returncode == 0 and path_data["accepted"]
                entry["path_gate"] = {"accepted": paths_ok, "spread": path_data["spread"],
                                      "errors": path_data["errors"]}
            added = Counter(block.split(b"\n", 1)[0].strip() for uid, block in objects.items()
                            if uid not in original)
            metrics = load(report)
            entry.update(drc=checks, output_sha256=board_hash, router_opens=metrics.get("open_after_total"),
                         removed_authorised=sum(uid not in objects for uid in authorised),
                         added_vias=added[b"(via"], added_tracks=added[b"(segment"],
                         accepted=kept and in_scope and paths_ok and counts_fit(checks, reference))
        evaluations[genome] = entry
        return entry

    def score(genome):
        entry = evaluate(genome)
        if not entry["accepted"]:
            return (1, genome)
        d = entry["drc"]
        return (0, d["opens"], sum(d["violations"].values()), entry["added_vias"],
                entry["added_tracks"], genome)

    def extend(pool, parents):
        for _ in range(20 * args.population):
            if len(pool) >= args.population:
                break
            a, b = rng.choices(parents, k=2)
            child = mutate(cross(a, b, rng), rng, [len(options) for options in channels], len(repairs))
            if child not in pool and child not in evaluations:
                pool.append(child)

    extend(population, population)
    for generation in range(args.generations):
        population.sort(key=score)
        history.append({"generation": generation, "evaluations": len(evaluations),
                        "leader": evaluations[population[0]]["trial"]})
        if generation + 1 == args.generations:
            break
        elite = population[:max(1, args.population // 3)]
        population = elite.copy()
        extend(population, elite)
        if len(population) == len(elite):
            break
    winner = min(evaluations, key=score)
    best = evaluations[winner]
    if best["accepted"]:
        target = copy_project(baseline.parent, args.out_dir / "best")
        shutil.copy2(args.out_dir / f"trial-{best['trial']:04d}" / target.name, target)
    if args.board.read_bytes() != source:
        raise RuntimeError("input board changed during search")
    return {"input_sha256": sha(source), "router_sha256": sha(args.router.read_bytes()), "seed": args.seed,
            "drc_runs": len(drc_by_board), "drc_reused": drc_reused,
            "input_drc": reference, "baseline": evaluate(first), "winner": best, "generations": history,
            "trials": list(evaluations.values())}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for flag in ("board", "config", "out-dir"):
        parser.add_argument("--" + flag, type=Path, required=True)
    parser.add_argument("--project", type=Path, default=ROOT / "tests/n32/N32-Control-RevF")
    parser.add_argument("--router", type=Path, default=ROOT / "build/openpda-route.exe")
    parser.add_argument("--kicad", type=Path)
    parser.add_argument("--seed", type=int, default=37)
    parser.add_argument("--population", type=int, default=6)
    parser.add_argument("--generations", type=int, default=3)
    parser.add_argument("--seconds", type=float, default=5)
    args = parser.parse_args()
    args.kicad = args.kicad or kicad_home() / "bin/kicad-cli.exe"
    if not (2 <= args.population <= 32 and 1 <= args.generations <= 30 and 0 < args.seconds <= 45):
        parser.error("invalid population, generation count or per-trial seconds")
    args.out_dir.mkdir(parents=True, exist_ok=False)
    config = load(args.config)
    if path_name := config.get("path_plan"):
        config["path_plan"] = args.config.resolve().parent / path_name
    results = search(args, config)
    report = args.out_dir / "summary.json"
    report.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print(report)
    return 0 if results["winner"]["accepted"] else 3


if __name__ == "__main__":
    raise SystemExit(main())
