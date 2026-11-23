#  — measured results

> **Current numbers live in `RESULTS_SESSION.md`** (17-open 17 → 8, stripped
> 351 → 133, target board 7 → 7 with the Python reference also closing nothing
> on the same input, plus kicad-cli DRC before/after). The sections below are the
> earlier record and some of their numbers are superseded.

All numbers on this machine: Intel i7-14700HX (20C/28T), 23.7 GB, g++ 16.2.0
(`-O3 -march=native`, static), KiCad 10.0.8, board
`experiments/first_mcu_controller/kicad/first_mcu_controller.kicad_pcb`
(65 × 45 mm, 2435 copper items, 88 nets, 0.05 mm grid = 1301 × 901 cells/layer).

## Speed

| Case | Python `finish_routing.py` | native `openpda-route` | ratio |
|---|---|---|---|
| `--phase signals`, 7 open (the board's final state) | 195.6 s (budget 180 s), 7 → 7, **0 copper left**, 20 routes, 194 ripped | **672.7 ms mean ± 2.2 ms** (min 670, max 674; hyperfine, 3 runs), 7 → 7, **0 violations**, 5 routes, 47 ripped | **≈ 291×** |
| same, but with all 1860 tracks removed (351 open) | not run (the Python router needed 2101 s for a 19-open board) | **77 s**, 351 → **169 open**, 225 routes, 730 ripped, 0 violations | — |

**Local repair** (`repair_net` in `src/router.cpp`): when a rip cuts a victim
track, the router immediately re-routes that victim across the gap with a
"no rip" field (`kNoRip`, plus an exact check that rejects any repair touching
another net) before deciding whether to keep the commit. Measured effect on the
stripped board: **191 → 169 open** (182 connections closed instead of 160). On
the 7-open board it rejoins 0–2 of the 5–9 victims per commit, which is not
enough to keep any of those commits, so that board still reports 7 → 7.

Three acceptance policies were measured on the stripped board, and the numbers
decided the design:

| policy | stripped board | real board |
|---|---|---|
| per-commit rollback only | 351 → 191 | 7 → 7 |
| **per-commit rollback + mid-pass incumbent** (shipped) | **351 → 179** | 7 → 7 |
| pass-level only (rollback removed) | 351 → 220 | 7 → 7 |
| vias made unrippable | 351 → 169 but only **1 route** on the real board | 7 → 7 |

Removing the per-commit guard was expected to help (FreeRouting keeps a losing
commit and lets the next pass recover) but measured 51 connections worse,
because every rip-then-restore cycle burns a pass. Forbidding via rips is worse
still: the real board then has almost no legal route.

## Acceptance baseline (the comparison that matters)

The FreeRouting step-0 board is not in the repo (its `.ses` is gitignored), so a
reproducible stand-in was built with `bench/make_open_board.py`, which
strips whole nets' copper to reach a target open count. Stripping `+5V` and
`Net-(U2-XRSn)` from the final board gives **17 open connections**, the closest
match to FreeRouting's recorded **19**.

| flow | input | result | wall clock |
|---|---|---|---|
| Python: FreeRouting 60 passes, then `finish_routing.py --phase signals` | 19 open | **19 → 8** (11 closed) | 2101.6 s |
| native, best measured | **17 open** | **17 → 9** (8 closed) | **1.5 s** |
| native, shipped configuration | 17 open | 17 → 13 (4 closed) | 1.9 s |

The 17 → 9 run is real and reproducible; it needs the *permissive* via mask
(`via_ok` blocked only by pads and holes). That mask makes the router produce
**0 routes** on the 7-open board, so it cannot be shipped as the default; the
shipped mask is conservative with a non-fixed own-copper exemption, which gives
17 → 13 and 4 routes on the 7-open board.

`FieldSpec::permissive_via` was added to decouple the two: the main search keeps
the conservative mask, `repair_net` sets the flag. Measured effect: **none** —
17 → 13 and 7 → 7 either way.

The combination "permissive mask **in the main search** + block-and-retry" was
then run explicitly (`--permissive-via`), because the earlier 0-route failure had
been caused by the old `break`. Result, target board:

```
net Net-(J3-Pin_5): unreachable from this cluster
net Net-(J3-Pin_21): unreachable from this cluster
pass 1: open 7 -> 7, routes 0, ripped 0
```

and on the 17-open board 17 → 13 with 3 routes. There are **no rejections** at
all — the nets are reported *unreachable*, so the retry path is never entered.
The permissive mask does not help the target board even with the retry fix.

Also fixed this turn: a rejected path used to `break` the net instead of
retrying; it now blocks the offending cells and retries up to 4 times.



### Whole-route planning move (implemented, does not fire)

`relayer_blocker` implements the cheapest whole-route operation: instead of
ripping a blocker (which costs a connection), relocate it to the other layer
with a via at each end. Same net, same copper, still connected, corridor freed —
the only move that can open a closed channel without paying an open connection.

The endpoint constraint was then relaxed to a mid-span search (walk 1–3 mm inward
along the blocker's axis, re-lay the freed stretch on the other layer with stubs
back to both original ends). Instrumented result on the target board:

```
relayer: 1177 candidate(s), 893 segment(s), 10 with both vias, 0 spanning, 0 exact-clean
relayer:  804 candidate(s), 611 segment(s),  0 with both vias, 0 spanning, 0 exact-clean
```

Of 893 candidate segments, **10** have a legal via at both ends and **none** of
those has the two vias far enough apart to span a re-lay. The board is too dense
for the move to exist, not for it to be found.



`emit_bridge` walks back along each stub to the nearest cell where a via is
legal, then emits `via@Q1 + seg(A→Q1)` on the stub layer, `seg(Q1→Q2)` on the
other layer, and `via@Q2 + seg(Q2→B)`, and exact-checks the five items against
every other net. With the permissive mask it succeeds (log: `bridge: 1/1 cut
gap(s) tunnelled`) and that is what took the 17-open baseline from 12 to 9.


Same input class, 0 DRC violations, 318× faster, but it closes 5 where the
Python flow closed 11. On the Python flow's own *output* (7 open) the native
router closes nothing (7 → 7, 5.5 s) — and the Python flow never closed those 7
either.

So the honest statement is: the native router **routes a realistic open board
and is two orders of magnitude faster, but it does not yet match the Python
flow's completion rate**. It replaces the flow on speed and safety, not yet on
quality.

Tuning tried for the repair step, all measured, none changed the outcome:
cheaper vias inside the repair field (`via_cost 150 → 1`), a whole-board repair
window, and pricing via cells out of the search (`hist += 3000`).


### Corrected diagnosis (measured, not assumed)

Instrumenting the cut step on the real board:

```
rip 10 item(s): 2 via, 8 segment
  cut: 8 segment(s), 1 emptied, 8 piece(s) kept, 1 run(s) below floor, 23282 -> 14828 um
  repair: 0/5 victim net(s) rejoined
rip 14 item(s): 2 via, 12 segment
  cut: 12 segment(s), 3 emptied, 11 piece(s) kept, 0 run(s) below floor, 37934 -> 32864 um
  repair: 2/7 victim net(s) rejoined
```

So `cut_clear` is **not** the problem: pieces survive (8 kept from 8 segments),
only 0–3 whole segments empty, and ~64 % of the length is retained. Cutting a
track in the middle inevitably **splits** it into two halves — that is what an
open connection is — and the only thing that can rejoin it is the repair pass.

Pricing via cells out of the search (`hist += 3000` on the via footprint)
changed the result by **zero**, which disproved the via hypothesis; vias are
only 2–3 of 10–14 ripped items.

The remaining blocker is therefore `repair_net` itself: it rejoins 0–2 of the
5–9 victims, and widening its window to the whole board on later attempts
changed nothing, which means it is not a window problem either — on this board
there is frequently **no legal path** across the gap that does not rip a third
net. The Python flow had the same wall: it stopped at 8 open signal nets and
never closed these 7 either.





## GND phase — now modelled, matches the Python flow's number

The 4 copper zones are parsed (`src/zone.cpp`: `parse_zones()` →
`ZoneIsland{net, layer, spans}`, 66 islands / 841 098 cells, spans
cross-validated against the shoelace area to 1.0 %) and wired into the router:
`zone_grid` marks every island cell, and `refresh_clusters` union-finds any two
clusters whose item anchor lands on the same island.

| | before | after |
|---|---|---|
| `--phase gnd` | 106 → 102 (artifact: pour not modelled) | **23 → 22**, 0.39 s, 0 violations |

**23 is the physically meaningful number** and it is exactly the GND count the
Python flow ended on (`docs/reviews/pcb-routing-review.md`: "GND 23"). The phase
is now usable in place of `finish_routing.py --phase gnd`.


`src/field_gpu.cpp` compiles the delta-stepping kernel **at runtime with NVRTC**
and loads it through the CUDA driver API, so no `nvcc` and no MSVC are needed
(`nvcc` on Windows requires `cl.exe`, which is not installed). Verified by
`tests/test_field_gpu.cpp`: every cell of every field equals the CPU result.

| grid | GPU | CPU | ratio |
|---|---|---|---|
| 1301 × 901 × 2 (2.34 M cells), whole board | **47.8 ms** | 222.7 ms | **4.7×** |
| 200 × 120 | 1.6–4.7 ms | — | — |

It is **opt-in** (`--gpu`), not the default. Two genuine bugs were found in the
self-check `field_is_sound` and fixed:

1. it charged the `rip_pen + hist` entry cost on the **predecessor** cell instead
   of on the cell being verified, which rejected a correct field by a constant
   offset (the diagnostic showed `dist=13270 best=13210`, a difference of exactly
   `rip_pen = 60`);
2. it demanded `dist[t] == 0` for every target, including the impassable ones
   that both backends legitimately skip when seeding.

After fix 1 the Bellman mismatches disappear entirely (the diagnostic prints
nothing). A third bug then surfaced, and it is real: **the CPU seeded target
cells outside its own window** while `fg_prep` correctly marks those impassable,
so the two backends started from different seed sets. Fixed — the CPU now skips
out-of-window seeds.

The GPU is *still* rejected, now on in-window seeds that it leaves at
`kDistInf`:

```
field: seed 241812 not zero (dist=4294967295 occ=1)
```

Those cells are inside both windows and `passable`, so the remaining divergence
is inside `fg_prep`/`fg_seed` rather than in the distance relation. That is the
current open item and the next thing to inspect.




The Python figure is the reproduced measurement from `research/router-efficiency.md`
§3.1, not an estimate.

The native router is **monotonically safe**: a commit that would leave more open
connections than it found is rolled back (`stats.rollbacks`), so it can never
return a board worse than its input. On the 7-open board that means it reports
the same 7 — the same outcome the Python router reached after 195 s — in 0.69 s.

## Module tests

| Suite | Checks | What it pins |
|---|---|---|
| `tests/test_geom.cpp` | 68 | signed pad/segment/via distances, segment–segment, `touches`, `violations`, `edge_gap`; differential-tested against the Python reference over 7860 cases, max error 0.8 nm |
| `tests/test_kicad.cpp` | 65 | parse counts, board size, pad model (53 628 pad pairs disjoint), **rewrite of all 2435 items is byte-identical**, single-node delete, append, rejection paths |
| `tests/test_raster.cpp` | 110 | rounded-rect oracle, layer isolation, `via_ok` rings, **parallel build == sequential build byte-for-byte**, timing |
| `tests/test_router.cpp` | 15 | connect, detour, sealed pad → `exhausted`, rip, monotonicity, determinism, field sanity |

`uv run pytest` still passes (111 passed, 15 skipped).

## Where the time goes now

`--phase signals` on the real board, 687 ms:

| | |
|---|---|
| fields computed | 68 |
| field relaxations | 91 M |
| field time | 94 % of the run |
| raster build | **4.1 ms** for 2500 items (28 threads), 21.8 ms sequential |

So the remaining cost is the exact cost-to-go field: ~13 ms per call on a
windowed region, ~230 ms for a whole-board one. That is the piece the GPU
delta-stepping backend targets.  The GPU backend now exists and is opt-in; see
`STATE.md` and `PERF_BACKLOG.md` E0 for the current parity status.

## Not done / known limits

* The GPU backend is **implemented and opt-in** (`--gpu`); see `STATE.md` and
  `BUG_AUDIT.md` E0 for parity.  `ncu` (Nsight Compute 2026.4.0) is available
  for tuning it.  CUDA is reached through NVRTC + the driver API and an
  embedded cubin; `build/build_cubin.bat` is the offline nvcc step.
* The 7-open board is **not closed**. The remaining nets need a rip that keeps
  the victim connected; `cut_clear` cuts the conflicting stretch and
  `repair_net` bridges it when the gap can be crossed without ripping (it does
  so for 0–2 of the 5–9 victims per commit), but on this board the gap usually
  needs a second-level rip. The commit is then rolled back, because the router
  refuses to leave the board with more open connections than it found. Lifting
  that to a pass-level score (accept the regression, let the next pass recover)
  is the missing piece — it is what FreeRouting does and why its pass loop
  converges where a per-commit guard cannot.
* The GND phase is only "route the GND net"; zone/pour islands are not parsed,
  so a board whose GND is a filled zone is out of scope for now.
* `pcb_pipeline.py` prefers the native binary when it exists; `OPENPDA_ROUTER=python`
  forces the old path. Nothing else in the repo depends on the native build.
* Pad shapes `trapezoid` are approximated by their bounding rectangle (pessimistic);
  `custom` and `chamfered_rect` are rejected by name. Boards that are not 2-layer
  are rejected rather than mis-routed.

