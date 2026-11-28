# openpda-route — command line reference

Complete reference for every option accepted by `build/openpda-route.exe`.
Generated/maintained by hand; `bench/check_cli_docs.py` fails if a flag in
`main.cpp` is missing here or a flag here no longer exists.

```
openpda-route --board IN.kicad_pcb --output OUT.kicad_pcb --phase signals|gnd
              [--report FILE.json] [options]
```

The router is a **single pass over one KiCad board file**. It reads `IN`, treats
existing copper as fixed unless a pass is allowed to rip it, appends new tracks
and vias, and writes a complete board to `OUT`. It does not read `.kicad_pro`;
pass the board's own rules explicitly (see *Design rules*).

## Exit status

| code | meaning |
|---|---|
| 0 | board written or requested diagnostics completed |
| 1 | fatal error (bad file, unreadable board, internal error) |
| 2 | usage error (unknown option, missing mode arguments, or conflicting paths) |
| 3 | board refused by a geometry, connectivity, or repair-group constraint |

Exit 3 is deliberate: the router never writes a board it cannot defend with
exact geometry.  Inherited pad/pad copper and inherited hole pairs are reported
separately and do not trigger exit 3.  The JSON report is still written before
the refusal, with `violations`, `edge_violations` and `hole_violations`.

## Input / output

| flag | default | meaning |
|---|---|---|
| `--board PATH` | required | input `.kicad_pcb` (text, KiCad 7–10) |
| `--output PATH` | required for routing | output board after the final check. Omit in diagnostics modes. |
| `--phase signals\|gnd` | `signals` | `signals` routes every net except GND; `gnd` routes GND only |
| `--report FILE` | none | JSON run report (counts, per-net opens, violations) |

The board must declare 2–8 copper layers. Copper layers are numbered F=0,
In1=1, … B=L-1 internally; nothing is bound by name. Blind/buried vias are
rejected (only through vias are supported).

## Design rules (manufacturability)

These define *what is legal*. They are not search parameters; changing them
changes the board rather than the effort spent on it.

| flag | default | meaning |
|---|---|---|
| `--grid MM` | 0.05 | raster pitch; the search cannot be finer than this |
| `--clearance MM` | 0.21 | board-default copper-to-copper distance |
| `--track-width MM` | 0.2 | width of new copper **and** the width the raster plans with |
| `--via-diameter MM` | 0.6 | via pad diameter |
| `--via-drill MM` | 0.3 | via drill diameter |
| `--hole-to-hole MM` | 0.25 | minimum drill edge distance, including non-plated holes |
| `--copper-to-hole MM` | 0 | minimum copper clearance to actual NPTH drills, including offsets and oval slots. Use the project's minimum in mm. |
| `--edge-clearance MM` | 0.5 | copper to board edge |

An item may carry a larger clearance than the board default (a pad's
`(clearance …)`, a per-net value, a neckdown piece); the requirement of a pair
is the larger of the two values. `--grid` is also the resolution of the
connectivity model: 0.05 mm matches KiCad's default and is what all measurements
use.

## Effort and search control

| flag | default | meaning |
|---|---|---|
| `--time-budget S` | 1800 | wall-clock limit for the phase |
| `--passes N` | 30 | maximum rip-up/retry passes |
| `--stagnant N` | 3 | stop after this many passes with no score improvement |
| `--threads N` | 0 | field budget; 0 = all cores, 1 = old serial semantics |
| `--batch N` | 0 | nets per parallel field batch; 0 = `--threads`. The batch is the unit of simultaneous move and changes the schedule (historical 4-layer measurement: 31 vs 34 opens) |
| `--cycles N` | 1 | outer passes -> prune -> passes cycles; each cycle is kept only if it strictly reduces the open count |
| `--pair-order smallest\|nearest` | `smallest` | which cluster a net connects first; `nearest` starts with the closest pair (historical 4-layer measurement: +1 open) |
| `--no-prune` | off | keep dangling stubs and idle vias (diagnostic; a historical 4-layer measurement put prune at ~18 s, but it has not been re-measured on the two benchmark boards, so do not quote it as a current cost) |
| `--rip-pen N` | 600 | price for entering another net's copper, in cost units |
| `--via-cost N` | 150 | price of a layer change, in cost units |
| `--layer-cost LAYER=N` | 1 | multiplier for straight and diagonal steps on a named copper layer, integer 1–1000. Repeat for additional layers. The CPU field supports unequal prices with `--focused-field`; a via keeps the configured via cost. |
| `--no-via` | off | prohibit new layer changes |
| `--repair-depth N` | 1 | recursion depth when a ripped net is revived |
| `--repair-budget N` | 24 | number of repairs one commit may perform |
| `--no-rip` | off | never rip foreign copper (pure additive run, every phase) |
| `--rip-signals` | off | let the signals phase rip; measured worse on the historical s17/bare/17-open smoke boards, so off by default |
| `--gnd-no-rip` | off | GND phase may not rip (signals unaffected) |
| `--gnd-rip` | accepted, no effect | kept for compatibility; GND ripping is the default |
| `--no-stitch` | off | skip the final free-bridge pass |
| `--stitch-source-proof` | off | check the source component before a final stitch repair. A component exhausted within 4,096 cells and disjoint from every target can skip the weighted field. An inconclusive check runs the ordinary field. Field counters measure the searches actually executed. |
| `--focused-field` | on for CPU routing | Use distances to both source and target tiles to bound searches during serial routing and repair. Accept a local result only when every omitted target and every route leaving the window costs more. The search keeps all equal-cost routes and uses the ordinary field if the proof is inconclusive. A bounded source-component check can also prove a full-board request unreachable. Such a proof settles zero weighted cells. |
| `--no-focused-field` | off | Use the ordinary CPU field for comparisons. If both field flags are supplied, the last one wins. Compare `field_relaxations` within the same mode. |

On the tenfold research branch, the default CPU final-stitch path can also
certify an unreachable source and enumerate the complete target-reachable
set in horizontal runs. A bound on the cost of a witness path guarantees
every counted cell would have a finite weighted distance. Such a solve adds
one field and its actual reached-cell count to the report. An inconclusive
certificate uses the ordinary weighted field. The explicit
`--stitch-source-proof` option can return immediately after the source proof.

For ordinary CPU source picks in a search window, the research build can
use the same reachability principle and separately check the artificial
window edges. A failed pick returns the exact settled count and original
widening decision. A successful pick supplies the weighted field used for
traceback. The field probe and GPU paths keep their existing behavior.

Cost units: 10 = one straight grid step (0.05 mm at the default grid), so
`--via-cost 150` is worth 0.75 mm of detour and `--rip-pen 600` is worth 3 mm.
The 600 default is measured: at 60 the reference board left dangling stubs that
DRC counted.

## Net selection and ordering

| flag | default | meaning |
|---|---|---|
| `--nets A,B,C` | empty | route only these nets within the phase and restrict companion copper edits to their scope. An unknown name is an error. |
| `--net-order A,B,C` | empty | route these nets first, in this order; the rest keep the difficulty order. One invocation, one grid, one congestion history. Unknown names are a hard error |
| `--rip-nets A,B` | empty | authorize these additional nets to yield when the phase permits rip-up. |
| `--edit-copper UUID,UUID` | empty | restrict edits to the listed input copper UUIDs within the network scope. |
| `--protect-copper UUID,UUID` | empty | freeze listed tracks and vias. KiCad locks and explicit protection take precedence. |
| `--region SPEC` | empty | restrict routing to this region; repeatable, the union is used. `RECT:x0,y0,x1,y1`, `POLY:x,y;x,y;...`, `CIRCLE:cx,cy,r` or `EXPR:<x/y expression>` (mm) |
| `--net-region NET=SPEC\|SPEC` | empty | per-net region list; replaces the global `--region` for that net. Shapes are separated by `\|` (a POLY uses `;` between points) |
| `--direction SPEC` | all 8 | allowed 45-degree track directions. `0,45,90` or `F.Cu:0,90;In1.Cu:90`; 0=E, 45=SE, 90=S, 135=SW, 180=W, 225=NW, 270=N, 315=NE. Vias/layer changes are not restricted |
| `--net-direction NET=SPEC` | empty | per-net direction override; same syntax as `--direction` |
| `--net-layers "NAME=L1,L2;…"` | empty | per-net layer mask; `F.Cu`, `In1.Cu`, `B.Cu`, `*` |
| `--hist-decay F` | 1.0 | multiply congestion history each pass; 0.85 lets old walls decay |
| `--reorder-nets` | off | re-sort nets by remaining opens every pass |
| `--partition N` | 0 | N×N tiles: nets living inside one tile first, cross-tile nets after; 0..64 |
| `--net-local-commit` | off | keep a commit that improves its own net even if the total rises |
| `--permissive-via` | off | field may place a via on foreign *soft* copper (commit still checks) |
| `--via-anywhere` | off | diagnostic: ignore the via keepout (not for production) |

## Post-refill prune

The router's zone snapshot is the fill from *before* its own new copper.  KiCad
refills after routing; a pour can then be cut around a late track/via.  The
supported cleanup is a second, routing-free pass over the refilled board:

```
openpda-route --board refilled.kicad_pcb --output cleaned.kicad_pcb \
  --prune-only --report cleaned.json --clearance ... --track-width ...
```

`--prune-only` cleans every net, or only the nets specified by `--nets`. It
honours KiCad locks and explicit UUID protection. A scoped routing or cleanup
run adds a `copper_edits` array to `--report`, with UUIDs, nets and replacement
relationships. With an explicit copper-to-hole minimum, the report records
that rule and any final audit violations, including the drill UUID and position.

This reads the real fill, runs the per-net prune, and writes only pieces that
keep every pad's reachable pad set and same-net plane set in **both** the
copper-only model (the conservative partition `open_of` reports) and the
copper+pour model.  `zone.cpp` also masks
`(keepout (copperpour not_allowed))` rule areas out of the fill, because KiCad
refills around them.  `bench/hades_route.py` runs this step
automatically after its first DRC/refill and accepts it only when DRC does not
get worse.

The gate treats every same-net `filled_polygon` as a connectivity node.  An item
joins it when any grid cell inside the item's copper lies on the island, so a
track crossing a plane in its middle counts even if neither endpoint is on the
pour.  A removal or trim is tested one item at a time and rejected when any pad
would lose a pad in the copper-only view, or a pad or an island in the
copper+pour view.  Keeping the copper-only view is what stops a plane-only path
from justifying a removal the refill could invalidate.  A whole pad-less,
plane-less component (for example a genuinely isolated single-layer via and the
tracks that hold it) is removed in one step by the final component pass.

A one-track-layer via that reaches a plane is deliberately kept: the gate proves
it carries a pad's only path to the plane.  KiCad's `via_dangling` rule still
flags it because the track is on one layer, even though the zone thermal connects
it.  Removing it would be wrong.

## Per-net clearance and neckdown

```
--net-clearance "GND=0.15;+5V=0.30;*=0.20"     # name=MM, "*" = every net
--neckdown      "GND=0.152/0.152/0.6"          # name=width/clearance/length, mm
```

| flag | default | meaning |
|---|---|---|
| `--net-clearance SPEC` | empty | per-net pair clearance; absent nets use `--clearance` |
| `--neckdown SPEC` | empty | within *length* of that net's pads, use *width* and *clearance* |
| `--dru-out FILE` | none | write a `.kicad_dru` with matching custom rules |

The pair requirement is `max(explicit-or-default)` on both sides. A value below
the board default only affects pairs where **both** items are in the tighter
class, so the intended workflow is: set `--clearance` to the tightest class and
raise individual nets. The raster grows each item by its own value.

Neckdown changes only the *emitted* copper near pads, not the width the search
plans with; the search still uses one width. Without a matching custom rule
(`--dru-out`), KiCad reports `track_width` errors for the narrow pieces because
they are below the netclass minimum.

## Width classes

| flag | default | meaning |
|---|---|---|
| `--width-schedule single\|pass` | `single` | `pass` routes the two width classes in separate passes, widest first |
| `--width-power MM` | 0.5 | power-class width used by `--width-schedule pass` |
| `--width-signal MM` | 0.2 | signal-class width used by `--width-schedule pass` |

Class membership: an existing track's median width if the net already has
copper, else a name heuristic (`GND`, `+5V`, `VCC`, `3V3`, … are power). Two
classes only.

## Fanout (escape stubs)

| flag | default | meaning |
|---|---|---|
| `--fanout` | off | one escape stub from every bare SMD pad of the selected nets |
| `--fanout-via` | off | put a via at the stub end when it fits (via-in-pad is rejected) |
| `--fanout-width MM` | 0 | stub width; 0 = `--track-width` (keeps DRC clean) |
| `--fanout-length MM` | 0.4 | stub length from the pad centre; extended to fit a via |
| `--fanout-clearance MM` | 0 | clearance the stub owes; 0 = board default |

Stubs are ordinary soft copper: a pass may rip one that is in the way, and the
final prune removes any stub that never got connected. A width below the board
minimum needs a custom rule, like a neckdown.

## Extra stages (all off by default)

| flag | default | meaning |
|---|---|---|
| `--window-repair` | off | after the passes, rip blockers in a failing net's window, repair, revive victims; score-gated |
| `--lns N` | 0 | N rounds (0..1000) of net-level ruin & recreate (delete the nearest nets around a failing connection, re-route them together); score-gated |
| `--pack N` | 0 | candidate-path packing: up to N (0..6; 2–6 useful) alternative paths per failing net, greedily pack a compatible set, commit atomically; score-gated |
| `--pack-nets N` | 32 | nets examined per packing round; 1..4096 |
| `--pack-rounds N` | 2 | packing rounds; 0..64 |
| `--best-of N` | 1 | run 2–8 search variants on the same input and keep the best whole board by (open, violations, vias, length) |

All of these accept a result only if the board score strictly improves, so none
can make a board worse. Measured on the four-layer board: window repair, LNS and
packing closed **zero** connections; `--best-of 4` was flat. They are kept
because they are score-gated and because a negative result is part of the
record.

## Global planner (`--plan`)

The planner is the global stage described in `PLAN_GLOBAL.md`: a 1 mm
coarse grid assigns each failing connection a corridor and a layer sequence,
the field router generates exact candidate paths inside it, an exact selector
picks a compatible subset, and the whole set is committed atomically (with a
CEGAR loop for rejected sets). It is **off by default** and every commit must
strictly reduce the open count, so it cannot make a board worse.

| flag | default | meaning |
|---|---|---|
| `--plan` | off | enable the planner for one round |
| `--plan-topology` | off | enable the obstacle and layer topology planner |
| `--plan-connected` | off | enable topology planning with connected in-tile fine components and copper reservation |
| `--plan-rounds N` | 1 | outer rounds; each re-generates candidates from the current board |
| `--plan-candidates N` | 4 | candidate paths kept per failing connection |
| `--plan-nets N` | 32 | failing connections examined per round |
| `--plan-cegar N` | 6 | re-solves after a rejected commit |
| `--plan-time S` | 30 | wall-clock budget for the whole stage |
| `--plan-lambda F` | 0.6 | objective price of ripping one existing item |
| `--plan-legal-only` | off | non-destructive candidates only |
| `--plan-no-corridor` | off | diagnostic: full-board candidates only |
| `--plan-corridor-only` | off | diagnostic: corridor candidates only, requires topology planning |
| `--protect-last-outlet` | off | veto a topology or group repair that closes an unresolved nearby pad's last sampled top-side escape |
| `--plan-strict-via` | off | candidate vias must pass the conservative via mask |
| `--plan-probe FILE` | none | write the residual classification and do not plan |

`OPENPDA_PLAN_DEBUG=1` prints, per failing connection, how many variants were
tried and why they were dropped. It is a developer diagnostic, not a flag.

`--plan-probe` reports the legacy planner's result for the nearest open pair of
each net at the plan stage. The JSON classes are `legal` for a path found with
foreign copper treated as a wall, `ripped` for a candidate that would displace
existing copper, and `blocked` when those attempts fail. `bench/plan_eval.py`
consumes this report.

Measured on the 4-layer OLIMEX board: `--plan` closes one connection
(32 -> 31 with `--gpu`), the 2-layer reference is unchanged, and the probe shows
24 of the 25 remaining failures have no path at all even when ripping is
allowed. See `PLAN_GLOBAL.md` §9 for the gate results.

### Read-only residual topology diagnosis

| flag | default | meaning |
|---|---|---|
| `--topology-probe FILE` | none | analyse the input snapshot and write a standalone JSON report |
| `--topology-max-cells N` | unlimited | cap the total settled cells across both reachability models |

~~~powershell
openpda-route --board input.kicad_pcb --topology-probe residual.json --nets "A,B" --no-rip
openpda-route --board input.kicad_pcb --output candidate.kicad_pcb --report route.json `
  --passes 0 --no-stitch --no-prune --plan-topology --plan-candidates 8 --plan-rounds 4 --no-rip
~~~

The probe honours the selected phase, nets, routing regions, layers,
directions and via enablement. To compare an authorised rip scenario on
signals, use `--rip-signals` with `--rip-nets` and optionally `--edit-copper`.
The fixed-only raster rebuild removes eligible foreign copper, preserving the
probed net, pads, holes, locked objects and the rest of the input. The
command takes one track width and writes only the JSON file.

The report gives each open pad-cluster pair a current-raster and fixed-only
reach status. `WALLED` means both permitted path orientations are unreachable
in the completed fixed-only raster. `CUT_OVERFULL` includes an axis-aligned
grid separator whose mandatory distinct-net crossings exceed the upper bound
on track slots in the reported layer subset. `CONGESTION` means the
fixed-only raster has a path and the scan found no overfull cut for this
pair. The current-raster status shows whether removing authorised copper
changed reachability. A reachable raster path can still fail exact geometry.
`BUDGET`, `UNKNOWN` and `UNSUPPORTED` distinguish capped floods, unrepresented
endpoints or cost overflow, and models involving neckdowns, same-net fills
or unrestricted via placement.

Each cut records the absolute coordinate, contributing net names, count
of required crossings, and the capacity and slack bound, including tight
cuts with nonnegative slack. The bound relaxes region restrictions and
omits already cross-cut nets from demand. It counts possible grid
separator contacts at the minimum required centre spacing, separately in
each layer. The scope is the configured track raster and its axis-aligned
cuts. Off-grid routes, finer pitches, rule changes and other cut shapes
can give different results.

### Obstacle and layer planning

The optional planner builds a 1 mm graph of transitions observed in the
fine raster. It explores alternate corridors using occupancy history and
alternative via prices. Ordered obstacle-ray crossings and the sequence of
via tiles identify the coarse classes. The fine field searches inside each
selected corridor with a separate via-site mask and checks its resulting
signature. Whole-board fine candidates are considered as well.

`--plan-connected` contracts mutually reachable fine cells within each
tile. Real directed moves join the components, including one-way moves
within a tile. Previously generated foreign copper can be reserved in the
search raster before generating a new net's alternatives. Geometry still
checks the final candidate. Topology selection prices a physical branch
as `0.25 + length_mm / 10 + 0.25 * lost_pad_pairs` before applying
`--plan-lambda`. A bounded search on a board copy also looks for a legal
replacement outside the removed branch's centreline footprint. A witness
adds its additional length and via cost. An unresolved search adds 0.5
and is counted separately from witnessed alternatives. Shared branches are charged once per selected batch.
Actual removals are limited to the authorised conflicting objects.

With `--plan-connected`, `--plan-no-corridor` and `--plan-corridor-only`
isolate candidate generation for A/B comparisons. Use `--plan-cegar 0`
to measure the generated conflict graph without writing any candidate
copper. The topology report includes the number of cross-net candidate
pairs alongside conflicts.

`--net-order` prioritises named nets when examining cluster pairs.
`--plan-nets` limits examined pairs per round and `--plan-candidates` limits
retained choices per net per round. The topology stage uses a minimum via
cost of one so the cost decreases at each traceback step. It uses the in-tree binary
selector with clearance and drill conflicts. Exact selection can continue
through rejected-set constraints on small instances. A commit has to
reduce opens, preserve prior pad and pour reachability on affected nets,
and pass exact geometry. The optional `topology` report object tracks
examined pairs, coarse corridors, refined candidates, pairs with at least
three candidates, realised classes and proven-optimal solves. Counts are
over all rounds. The exactness of a solve applies to the candidates generated
for that round.

## GPU field

| flag | default | meaning |
|---|---|---|
| `--gpu` | off | compute fields on CUDA when the region is large enough |
| `--no-gpu` | off | force the CPU (cancel a previous `--gpu`) |
| `--gpu-min-area CELLS` | 5,000,000 | below this many cells the launch cost dominates |

The GPU is an opt-in speed path.  For the case it accepts (no `--net-layers`,
no `--permissive-via`, no region/direction mask, `.kicad_pcb` with at most 8
copper layers) `fg_prep` receives the same four planes as the CPU, including
`via_ok_fixed` and `allow_rip`, and rejects conflict seeds; the field is then
verified against the Bellman condition before use and falls back to the CPU if
any sampled cell disagrees.  `test_field_gpu` now compares every cell of the
full matrix (windows at all edges/corners, 1x1/1xN/Nx1, partly off-board,
non-cell-aligned, 2/4/8 layers, via/rip variants, delta 7/64, blob/NVRTC/PTX)
and requires zero mismatches; the window rule mirrors `compute_field_cpu`
exactly.  The upload cache is content-checked byte for byte (the
`(Grid address, version)` pair is only a hint), so a new grid at a reused stack
address cannot read stale planes.  `OPENPDA_GPU_KERNEL=blob|nvrtc|ptx` selects
the kernel path so all three can be proven equivalent.

GPU environment diagnostics (not parser flags):

| variable | meaning |
|---|---|
| `OPENPDA_GPU_KERNEL=blob\|nvrtc\|ptx` | force the embedded cubin, NVRTC, or PTX path; default prefers the cubin when its hash matches |
| `OPENPDA_GPU_DELTA=N` | bucket width for delta-stepping (default 1024; test/bench only) |
| `OPENPDA_GPU_TRACE=1` | print kernel/round timing and the round loop to stderr |
| `OPENPDA_PREP_DEBUG=1` | print the `fg_prep` arguments |
| `OPENPDA_GPU_PROBE=1` | check the seed list and the zero-distance seeds on the device |

## Diagnostics

### Field probe

```powershell
openpda-route --board swclk-seed.kicad_pcb --field-probe diagnostics/swclk `
  --nets /SWCLK --field-target J2.5 --field-source U1.24 --grid 0.025 `
  --track-width 0.16 --clearance 0.157 --copper-to-hole 0.25 --no-rip --field-raw
```

| Flag | Meaning |
|---|---|
| `--field-probe PREFIX` | Write `PREFIX.json` and one `PREFIX-LAYER.png` per copper layer. Conflicts with board and routing-report outputs. |
| `--field-target REF.PAD` | Seed the selected copper cluster. A pad UUID or `cluster:N` also selects a cluster. Errors list the available clusters. |
| `--field-source REF.PAD` | Mark and query an optional source pad or cluster. An unreachable source adds a frontier and ranked blockers with coordinates, UUIDs and branch details. |
| `--field-window X0,Y0,X1,Y1` | Inclusive calculation window in KiCad millimetres. The manifest records the actual clipped grid bounds. |
| `--field-max-cells N` | Settle at most N cells per search. The normal time budget also applies. |
| `--field-max-cost N` | Use a fixed color range from 0 to N. Use the same value across comparisons. |
| `--field-raw` | Emit six-byte grid records alongside each PNG. The manifest describes state codes and overlays. |
| `--field-vias` | Overlay raster-legal layer changes in cyan. |

The probe computes the full requested window on the CPU with zero initial
congestion history. It uses the configured width, clearance, layer and direction
masks, region, and via and rip costs. An exhausted budget limits the field to
settled values and labels other passable cells as pending. Distances, overflow,
fixed cells, rule masks, soft copper and unreachable cells have distinct states.
The full raster is limited to 24 million layer-cells, and each PNG to 8192
pixels per axis and 8 million pixels total. Every pixel represents one cell
center, with columns increasing along +X and rows increasing along +Y.

### Mixed-grid search

```powershell
openpda-route --board swclk-seed.kicad_pcb --output swclk-mixed.kicad_pcb `
  --nets /SWCLK --grid 0.05 --mixed-window 26,14,31,19 --report swclk-mixed.json `
  --no-rip --track-width 0.16 --clearance 0.157 --copper-to-hole 0.25 --via-cost 85
```

`--mixed-window X0,Y0,X1,Y1` enables additive routing between two pad clusters on
one net. The window uses KiCad coordinates aligned to the coarse raster. The
interior has half the coarse pitch and the exterior uses the configured grid.
Coincident seam cells connect on the same copper layer. The coarse step cost
is doubled to match physical fine-grid distance and a via is charged once.
The report includes settled cells per raster, seam positions, cost and outcome.
Geometry and reachability gates run before the output board is written.

`--fewest-turns` breaks equal-cost ties on the mixed graph by minimizing bends
and then single-step runs. The traceback has a budget and its copper goes
through the same candidate checks. The report records the number of bends and
whether the tie search completed.

`--auto-refine` uses the same single-net additive entry as `--mixed-window`.
It locates open pad clusters, prioritises dense pad neighbourhoods and
tries aligned local windows within the configured time budget. The report
shows the selected window and verified coarse-to-fine seams.

### Group repair and path measurement

```powershell
openpda-route --board input.kicad_pcb --repair-group group.plan `
  --group-report group.json --output candidate.kicad_pcb --copper-to-hole 0.25
```

`--repair-group PLAN` reads one directive per line and ignores comments after
`#`. `--group-report JSON` records the proposed changes, length tolerances,
occupancy metrics and decision. Omit the board output for measurements and
candidate inspection. Plan directives are:

| Directive | Meaning |
|---|---|
| `via-length MM` | Total full-stack barrel length for the distance metric. Required for path measurement. |
| `path NAME EXTRA_MM FROM TO [FROM TO …]` | Sum the shortest connected centreline paths between each same-net pad pair, plus a fixed allowance for component spans. Each endpoint is a reference and pad number, or a pad UUID. |
| `spread NAME MAX_MM PATH PATH […]` | Require the longest minus shortest of the selected paths to fit the limit. Two paths express a P/N tolerance. |
| `preserve PATH` | Freeze every input copper object used on that endpoint path. |
| `scan` and `max-bridge MM` | List unbranched bottom bridges up to the given length, default 3 mm. |
| `lift VIA_UUID` | Lift the unbranched bottom bridge terminating at the via, preserving its widths. |
| `reroute UUID` | Stage removal of an authorised object and route its net on the candidate. Several directives form one transaction. Use the routing region to bound repairs. |
| `auto-reroute` | Stage the objects expressly listed in `--edit-copper` and route the open `--nets` together with the affected authorised nets. Both arguments are required. |
| `escape-via PAD E\|W\|N\|S FIRST_MM LAST_MM STEP_MM` | Sample legal top-side leads and via centres outward from an authorised pad. Multiple directives are tried jointly within the time budget. |
| `detour` | Try a local re-route when the direct lift has no admissible candidate. |
| `connect NET` | Add a target net to the same repair transaction without removing its tracks. |
| `corridor NAME RECT:X0,Y0,X1,Y1` | Run a named global-region trial. Supply several to compare candidates. |
| `underpass UUID FROM_MM TO_MM` | Move an interior interval of a top-layer segment to B.Cu. Distances are along the input segment from its start. The two via centres, bends and all replacements go through the group gate. |
| `outlet NAME PAD RECT:X0,Y0,X1,Y1 X,Y [X,Y …]` | Probe nominated F.Cu exits from a pad on the frozen input and staged boards. A proposal that closes the pad's last reachable exit is rejected. The report compares costs inside the window. |
| `ground-via-purpose PURPOSE UUID` | Classify a GND via by its existing UUID as `decoupling-return`, `interface-discharge` or `plane-stitching`. Other vias remain `unclassified`. |
| `reuse-fit TRANSFORM PREFIX_MM FROM_A TO_A FROM_B TO_B UUID…` | Copy a legal connected prefix anchored at TO_A, then finish the target net with the fine router. The far endpoint is validated in the final path check. |
| `reuse ORIENTATION SRC1 DST1 SRC2 DST2 UUID [UUID …]` | Copy an existing copper pattern by an explicitly mapped pair of pads. Orientations are R0, R90, R180, R270, MX, MY, MD and MA. All target geometry, connectivity and path limits apply. |
| `reference-plane NET LAYER` | On a single refilled board, report where each measured path projects onto gaps in the selected filled plane. |
| `return-corridor NAME PATH FROM TO MAX_MM [LAYER,LAYER]` | Measure the smallest sampled half-width around a signal projection that connects two real pads on the reference net. Uses stored fill, actual same-net copper and real plated transitions. Exports bottleneck coordinates and a PNG per reference layer. |

A candidate is written only after preserving pad and stored-plane reachability,
meeting the path limits, passing exact geometry checks and improving connectivity,
via count or bottom-layer length. `--group-comparison` lets the caller write
a legal alternative to a separate comparison file when the footprint metrics
do not improve. Run KiCad refill and DRC on the candidate copy.
The plane projection reports sampled geometric coverage from stored filled
polygons. Use separately refilled copies to compare the input and candidate.

The group report includes `before_longest_bottom_path_mm` and
`after_longest_bottom_path_mm`. These are the largest shortest centreline
paths across connected B.Cu points, so side branches at a tee do not
inflate the length. Ground via purpose counts record the supplied annotations
before and after the trial. With `--protect-last-outlet`, equal-open
candidates are compared by the number of lost local outlets and by positive
detour cost on surviving outlets. Adjacent reachable perimeter cells count
as one outlet arc.

| flag | default | meaning |
|---|---|---|
| `--verbose` | off | per-pass and per-commit logging on stderr |
| `--quiet` | off | suppress the router's own log (the final JSON line still prints) |
| `--self-check` | off | run the extracted field routine next to the inline one and report disagreements |
| `--field-extracted` | off | drive the ladder through `compute_net_field` (reproduces the old crash; ASan tool) |
| `--help`, `-h` | — | print the short usage and exit 2 |

## Report JSON

`bench/routing_genetic.py` runs bounded adaptive routing experiments on N32
project copies. Its JSON config supplies `nets`, optional `grid`, `width` and
`via_cost`, plus optional `channels` mapping each net to a list of
`{"region": "...", "layers": "..."}` alternatives. `repairs` contains
`{"nets": [...], "uids": [...]}` authorised sets. Optional `path_plan` is a
read-only `via-length`, `path` and `spread` plan relative to the config file.
Disconnected paths or a failed spread veto the candidate even when KiCad
passes. Every accepted result
preserves copper outside its edit allowance and passes the comparative
KiCad refill, DRC and schematic parity gate. The summary includes the
fixed baseline, generation leaders, all trials and the selected board.
Within a search, trials share one project snapshot and KiCad configuration.
Identical board bytes reuse the native DRC report. The summary's `drc_runs`
includes the input check, and `drc_reused` counts trial cache hits. Each
trial retains its own report, copper-authorisation check and configured path gate.

Top-level keys: `board`, `output`, `router`, `backend`, `phase`,
`rules{grid_mm,clearance_mm}`, `passes`, `routes`, `ripped_items`, `rollbacks`,
`fields`, `field_relaxations`, `search_exhausted`, `search_rejected`, `seconds`,
`field_seconds`, `precompute_seconds`, `precomputed_fields`, `wasted_fields`,
`wasted_field_seconds`, `sealed_fields`, `widened_fields_skipped`,
`plan{candidates,selected,ripped,conflicts,cegar,objective,seconds}`,
`stages{build,passes,precompute,stitch,plan,pack,window_repair,lns,prune,cycles,unaccounted}`,
`open_before_total`, `open_after_total`, `open_before{}`, `open_after{}`,
`unroutable_nets[]`, `changes{deleted,tracks_added,vias_added}`, `violations`,
`edge_violations`, `hole_violations`, `inherited_below_target`, `note`.

`sealed_fields` counts exhausted level-0 fields whose reachable set touched no
artificial window edge (a window edge strictly inside the board); such a field
is the entire connected component, so widening cannot help.
`widened_fields_skipped` counts the escalation levels (1 and/or 2) not computed
because of that certificate.  Both are real-work counters and are summed over
nested `--cycles` sub-runs.

`field_seconds` is the total time inside field computation (CPU or GPU backend,
summed over worker threads), including precomputed fields that were never
consumed and every nested `--cycles` sub-run (kept or rolled back).  It can
exceed wall `seconds`; `wasted_field_seconds` is the discarded subset.
`fields` still counts **consumed** escalation levels only, and
`precomputed_fields`/`wasted_fields` count the parallel precompute levels.
`precompute_seconds` is wall inside the batch calls and is nested in
`stages.passes`.  Stage timers are cumulative over the call tree;
`stages.cycles` is a subset of the partition (not an extra term), and
`stages.unaccounted` is the residual (fanout, final rescoring, bookkeeping).

`open_*` count the phase's selected nets using the router's own connectivity
model; kicad-cli DRC is authoritative (`note` says so).

## Compatibility notes

- `--depth` and `--keep-stubs` appeared in the old usage text and were removed;
  they are rejected now.
- Board rules are **not** read from `.kicad_pro`. Pass `--clearance`,
  `--track-width`, `--via-diameter`, `--via-drill`, `--hole-to-hole` and
  `--edge-clearance` explicitly for anything other than the defaults.
- The router is deterministic for a fixed input and option set; `--best-of`,
  LNS, packing and the planner are deterministic too (no random seeds).
  Different `--threads`/`--batch` values are different schedules and can give
  different (all legal) boards; `--best-of` now includes batch variants.
- KiCad 5 boards are accepted: `(module ...)` parses like `footprint`,
  `(net 3 GND)` uses the name (not the code), and a rounded outline
  (`gr_arc`) is approximated by its endpoints, i.e. the bounding rectangle.
  A non-rectangular outline is still refused.
- `bench/hades_route.py` is the reference real-board run: strip, purpose
  order, fanout, GND, DRC with `--refill-zones`, then a non-destructive closing
  pass on the nets the DRC still reports.

## Behaviour changes in the exact/plane round (2026-11-18 late)

- **Signals are additive by default**: the measured policy is `--no-rip` for
  `--phase signals` and rip-up for `--phase gnd`.  `--rip-signals` restores the
  old destructive signal pass.  On the historical s17 / bare / 17-open smoke
  boards the additive signal run was 30 / 50 / 7 opens against 34 / 57 / 9 with
  ripping; those boards are no longer performance benchmarks.
- **Exact clearance**: every accept/reject uses integer nanometres
  (`geom::clear_enough`), not `clearance >= need - 1e-4`.  A pair exactly on the
  limit is legal; one nanometre under it is not.
- **Any closed `Edge.Cuts` outline is accepted**, including arcs, circles and
  cutouts.  Arcs are flattened with a 10 um chord error; a board away from (0,0)
  is translated internally and written back at its original origin.
- **Zones are search targets, not assumed connectivity**.  Only
  `(filled_polygon)` data is used.  A KiCad 5 file has none: the router warns and
  ignores the zone; run `tools/refill_zones.py` (or open the board in KiCad)
  first.  `bench/hades_route.py` does this automatically.
- **Validation**: `--phase` accepts only `signals`/`gnd`; `--grid` must be
  0.005-2 mm; clearance/width/via numbers must be positive and
  `--via-drill < --via-diameter`; `--net-layers In<k>.Cu` must name an inner
  layer of this board.
- **`--best-of N`** divides the phase budget across the N variants instead of
  giving each the full budget.
- The board write is checked for a short write; `--report` is written after the
  board on success, and is still written before an exit-3 refusal.

## Regions and directions

A region is a hard keep-in: the field cannot enter a cell outside it, the
traceback cannot leave it, fanout checks it, and a committed path is rejected if
any of its copper cells is outside.  The board outline is always applied on top,
so a region may be larger than the board without making the outside routable.

`--region` is global (repeatable; the union is used).  `--net-region` replaces
the global set for one net, which is how `--nets A,B --net-region A=...` gives
each net its own area.  `EXPR` is a predicate over `x`/`y` in millimetres with
`+ - * /`, comparisons, `&&`, `||`, `!` and parentheses, e.g.
`EXPR:x>10 && x<20 && y>5 && y<15`.

`--direction` restricts the **moves** a track may take, not a whole layer: a net
may bend between any of the allowed directions, and a via may always change
layer.  The eight directions are clockwise from +x with y down, so 0=E, 45=SE,
90=S, 135=SW, 180=W, 225=NW, 270=N, 315=NE.  `--direction 0,90` is Manhattan;
`--direction 45` is a single diagonal.  GPU fields decline a direction mask
(CPU fallback) so both paths use the same rule.

## Building with Clang/LLVM

**Clang is the only supported build.**  GCC builds, GCC PGO and GCC binaries are
retired; do not update or benchmark them.  The GCC `-mno-avx`/PR target/54412
note is kept only as historical context.

The LLVM build targets the MSVC-compatible ABI and is built with:

```powershell
pwsh -File build/build_llvm.ps1 -Out build/openpda-route-llvm.exe
```

It uses the Visual Studio BuildTools headers/libs, `clang-cl`, `lld-link`,
`-flto`, `-fprofile-generate`/`-fprofile-use`, and `/arch:AVX2`.  The CPU
baseline, the compiler/SDK paths and the CUDA cubin target are parameters
(`-Cpu avx512|baseline|avx|native`, `-ClangRoot`, `-MsvcRoot`, `-SdkRoot`,
`-CudaArch`); see `README.md`, "Build parameters".  Build `-Cpu baseline` when
the binary must also run on CPUs without AVX2, and treat an AVX-512 build as
untested.

Reproducibility:

- The link uses `/Brepro`; two `-SkipPgo` builds of one source are
  byte-identical.
- Development A/B may use `-SkipPgo` on **both** sides: it is fast (~2 min),
  deterministic and has minimal layout noise, so it is the preferred screening
  tier.  Every final claim and delivery gate uses the frozen-profile PGO build
  on both sides.  Never compare `-SkipPgo` against PGO.
- PGO training now runs the pinned STM32/Hades boards (local copies) with
  `--threads 1` and generous time budgets.  The resulting profile is still the
  only non-reproducible input, so freeze it: `build_llvm.ps1` writes
  `<ObjDir>/openpda.profdata`, and `-Profile <file>` rebuilds byte-identically
  from it.  The current delivery profile and binary hashes are in
  `ARTIFACTS.md`; record a new pair after any retrain.

```powershell
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-clean.profdata `
    -Out build/openpda-route-final.exe -ObjDir build_llvm_final
```

`profiles/` is a local input and is not tracked by git; the profile, the
delivery binary and the benchmark boards are described in `ARTIFACTS.md`.

`-O3` is deliberately **not** used: measured with Clang 23.1.5 it took 30.4–30.9 s
on the historical s17 board against 8.25 s for `/O2` (with PGO, LTO and either
vectorisation or unrolling disabled); the historical bare four-layer board was
163 s against 44 s.  The regression is recorded in `BUG_AUDIT.md`; do not switch
the build to `-O3` without re-measuring on the two benchmark boards.

`--gpu` remains an optional, **opt-in** speed path (default off).  Window
parity is fixed and verified: `field_gpu` is green under both the Clang LTO and
the no-LTO diagnostic profile, and STM32 GPU fields reproduce the CPU P0
hashes exactly with zero self-check rejections.  The CPU self-check is still a
safety net: a rejected field is thrown away and recomputed on the CPU, and the
report says `"backend": "cpu (gpu field rejected by self-check)"`.  The GPU
declines `--net-layers`, `--permissive-via`, region/direction masks and more
than 8 copper layers and falls back to the CPU.  Note the default
`--gpu-min-area 5000000` is larger than the STM32 board, so lower it to engage
the GPU there.  `OPENPDA_GPU_KERNEL=blob|nvrtc|ptx` selects the kernel path for
parity checks.  The DOS/Windows `getenv` deprecation warnings from the MSVC CRT
are expected and harmless.

