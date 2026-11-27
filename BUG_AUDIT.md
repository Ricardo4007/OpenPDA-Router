# Bug audit — 2026-11-18 late round

Four independent read-only audits (KiCad I/O, raster/field, router core, CLI/bench)
plus a self-review.  Every item below was checked against the code; the ones
marked **fixed** have a regression test or a measured before/after.

## Fixed (would have produced wrong copper or a wrong report)

1. **`rewrite` deleted replacement copper.**  Rip/prune/relayer create pieces
   with `legacy = true, uid = 0`.  The writer deleted the original span (uid not
   alive) and skipped the piece (`!legacy`), so the track vanished from the file
   while the router still scored it.  The writer now emits every non-pad item
   with `uid == 0`; `legacy` no longer controls output.
2. **KiCad ≤ 9 net codes were read as names.**  A track's `(net 3)` became the
   net name "3", splitting pads and tracks of the same net.  The board-level
   `(net <code> <name>)` table is parsed and used; `(net "GND")`, `(net 3 GND)`
   and `(net 3)` all resolve to the same net.
3. **KiCad 5 zones were dropped.**  `quoted(body, "net")` only matched
   `(net "…")`; v5 writes `(net 3) (net_name GND)`.  The parser now accepts
   `net_name`, quoted and numeric forms, and reports a zone without
   `filled_polygon` instead of silently ignoring it.
4. **Rounded/concave outlines were modelled as the bounding rectangle.**  Arcs
   contributed only their endpoints, so the cut-away corners were routable.  The
   outline is now a closed polygon set (arcs flattened at 10 µm chord error,
   `gr_circle` included, endpoints snapped within 10 µm); the raster blocks the
   outside and the exact edge check keeps copper inside.
5. **Board away from (0,0) was rejected.**  The board is translated internally
   (`Board::origin_*`) and new copper is written back at the original origin;
   zones are translated by the same offset.
6. **`via_ok_fixed` was never reset.**  `make_pristine` reset `occ`, `fixed`,
   `via_ok` and `pad_near` but not `via_ok_fixed`, so every ripped via kept a
   permanent no-via disc.  Reset added; `mark()` now also paints the pad/hole
   planes for the item it just committed.
7. **`build()` skipped the pad/hole planes when `workers <= 1`.**  A single-CPU
   machine (or a one-item board) got `via_ok_fixed ≡ 1`.  The serial path now
   runs the same guard painting.
8. **`max_grow` ignored an item's own clearance.**  A `--net-clearance 1.0` ring
   was clipped by the band splitter.  It now uses the item's effective clearance.
9. **Stale cluster indices after a rip.**  `Cluster` holds positions in
   `board.items`; a cut shifts every later item.  Only the routed/victim nets
   were refreshed.  Rip/rollback/best-restore now `refresh_all`; a pure append
   refreshes only the routed net (correct and much faster).
10. **Rejected paths could poison `occ` forever.**  `kOccConflict` is impassable for
    every net and was never restored.  The region-rejection branch saves and
    restores its cells when the net's attempt loop ends.  The clearance-rejection
    branch deliberately keeps a pass-scoped hard wall: the rejected path is
    geometrically illegal against a fixed pad or hole, and blocking its cells
    stops the other nets from spending fields on the same dead end; `build()`
    clears the wall at the start of the next pass.  This is measured, not an
    oversight: restoring clearance rejections instead cost 19 connections on the
    zoneless four-layer board (91 -> 110 unconnected after refill+DRC), while
    the Hades signals phase gained one (6 -> 5).  The wall stays.
11. **The anti-ping-pong key was inserted with the wrong orientation.**  It was
    stored as `(ripper, victim)` and queried as `(victim, ripper)`, so A and B
    could rip each other forever.  Insertion now matches the query.
12. **`--cycles` kept a flat cycle.**  The doc says “strictly reduces”; the code
    kept `after == before` and shipped the churn.  Restore is now `after >= before`.
13. **`source_try` was not reset after a commit.**  A shrinking cluster list
    could exit a net with a connection still open.  Reset added.
14. **The window-escalation guard was inverted.**  A small box skipped the
    whole-board level exactly when it needed it.  The guard now checks whether
    the level-1 window already covers the board.
15. **Same-net hole-to-hole was never checked.**  The commit skipped same-net
    pairs and the raster via plane is net-agnostic, so two vias 0.05 mm apart
    could be written.  `holes_clear` is now shared by fanout and the commit,
    including vias inside one new bundle.
16. **`cut_clear` used the board default clearance.**  A `--net-clearance` net
    could leave a surviving victim piece inside its own required gap.  The cut
    uses the pair's `needed_clearance`; `relayer` uses `query_reach`.
17. **`--no-rip` did not gate pack, the planner or window repair.**  All three
    now respect it; net-0 copper is never ripped (it has no owner to repair it).
18. **Post-pass stages ignored the deadline.**  pack/window/LNS now check it;
    LNS sub-runs get the remaining budget and no cycles/plan.
19. **GPU seeds were not filtered and the kernel ignored `allowed_layers`.**
    Seeds are filtered on the host (fixed/passable/layer/window/allow mask);
    `--net-layers` and `--permissive-via` fall back to the CPU because the kernel
    does not implement them.
20. **`hist` decay did not bump `Grid::version`.**  The GPU kept an undecayed
    copy and its field was rejected by the soundness check every pass.
21. **CLI validation and write order.**  `--phase` only accepts
    `signals`/`gnd`; `--grid` is 0.005–2 mm; clearance/width/via numbers must be
    positive and `--via-drill < --via-diameter`; unknown `--nets`/`--net-order`
    names are hard errors; `In<k>.Cu` on a 2-layer board is an error; the board
    write is checked for a short write; the report is written after the board on
    success and before an exit-3 refusal.
22. **`--plan-probe --plan` mutated the board.**  The probe is now read-only.
23. **Prune had no connectivity gate.**  It is now snapshotted and reverted if
    the open count increases.

## Known/open (documented, not hidden)

- **KiCad 5 zones need one refill.**  A v5 file has no `filled_polygon`; the
  router warns and ignores the zone.  `bench/hades_route.py` runs
  `tools/refill_zones.py` automatically; a user must do the same (or open the
  board in KiCad) before routing.  Treating the outline as solid copper was
  measured: 12 over-merged connections and 22 DRC opens.
- **The writer emits KiCad 10 syntax** (`(net "name")`, `uuid`, quoted layers)
  for new copper even on a v5 file.  The untouched body keeps its old syntax.
  KiCad 10 reads this; a v5-only KiCad may not.  A version-aware writer is the
  proper fix, not attempted here.
- **GPU parity is deliberately partial.**  `--net-layers`, `--permissive-via`
  and the own-copper via exemption run on the CPU.  The GPU is a speed path, not
  a second semantics.
- **`via_dangling` 11-13** on Hades: these are one-track-layer plane drops.
  The zone-aware prune gate now models the pour as a connectivity node and
  proves that removing one would take away a pad's only path to the plane, so
  they are kept deliberately.  KiCad's rule flags a via with a track on only
  one layer even when the zone thermal connects it; that is not missing copper.
- **Prune's local attachment test** still looks at endpoints.  The reach gate
  makes that safe: a track whose only attachment is a crossing, or whose middle
  lies on a pour, is kept whenever removing or trimming it would shrink a pad's
  pad set or island set.  The endpoint test is now a cleanup heuristic, not the
  correctness boundary.
- **`cluster_signature`**: fixed -- the hash mixes layer, radius and the full
  64-bit key, so front/back copies of a run no longer share a `proven` verdict.
- **Planner coarse cells**: a source cell that is also a target can yield a
  one-cell corridor.  The stage falls back to the full board, so this is wasted
  work, not wrong copper.
- **Back-side footprints and footprint-local zones**: covered by fixtures (a
  mirrored B.Cu footprint and a zone inside a rotated footprint); the parser
  applies the frame once and does not double-mirror.
- **`zone.cpp`'s scanner**: quote-aware; a property containing `(keepout)` or
  `(zone` no longer discards a real zone.  The keepout (`copperpour
  not_allowed`) is returned as a masking island.

## Verification

- `geom` 81, `raster` 120, `kicad` 97, `router` all green (including the three
  prune/plane fixtures and the new early-stop fixture), `select` 17, `planner`
  21, `region` 23, `field_gpu` PASS under both the Clang LTO and the no-LTO
  diagnostic profiles (E0 closed; see the GPU section below); `pytest` 111
  passed / 15 skipped; CLI-doc 77 parser flags readable.
- Hades full strip/refill/signals/GND: 7 unconnected / **250** violations in the
  delivered P0 run (refill-dependent; pre-P0 238; original 0 / 316), with 1 track
  + 11 via dangling.  Two identical s17 runs produce byte-identical boards.
- s17 / bare / 17-open / STM32 signals: **29 / 28 / 7 / 0** opens with the
  delivered P0 signal policy; wall clocks 5.33 / 17.31 / 0.61 / 0.55 s.

## Feature (user request): runtime regions and 45-degree directions

- `--region` / `--net-region`: hard keep-in areas.  Shapes: `RECT`, `POLY`,
  `CIRCLE`, `EXPR` over `x`/`y` in mm.  The field's `allow` mask, the traceback,
  fanout (pad, stub midpoint, via), the commit cell check and the bridge check
  all use the same mask.  A net with `--net-region` uses that list instead of the
  global list, which is the per-net granularity the request asked for.
- `--direction` / `--net-direction`: 8 signed 45-degree move directions, per
  layer (`F.Cu:0,90;B.Cu:90,180`) or per net.  A disallowed move is not offered
  by the CPU field and not accepted by either traceback.  Vias/layer changes are
  unrestricted.  The GPU declines such a field (CPU fallback).
- Defaults are byte-identical to the old behaviour: no regions, all directions.
  s17 / bare / 17-open / STM32 reproduce 30 / 50 / 7 / 0 opens, and the region +
  direction smoke test on the STM32 board gives 18 routes, 4 opens, 0 outside
  cells, 0 diagonal segments.
- Tests: `test_region` 23 checks (shapes, expression grammar, direction bits,
  mask, malformed input).
- Known limits: regions are xy-only (they apply to every layer); a `POLY` is
  even-odd; `EXPR` is evaluated at cell centres; `--direction 0,90` is signed
  east/south, use `0,180` for the horizontal axis.  Fanout is checked at the pad,
  stub midpoint and via, not every cell of a non-convex stub (the main pass and
  the commit are cell-exact).

## Confirmed defects (2026-11-19)

These are defects, not design scope.  None of them is fixed in the delivered
PGO+LTO binary; they are recorded here so the next change starts from the truth.

1. **The writer always emits KiCad 10 syntax.**  `render_item` writes
   `(net "name")`, `uuid` and quoted layer names (`src/kicad.cpp:981`).
   On a v5/v7 file the untouched body keeps the old syntax, so the output is a
   hybrid; a KiCad that only understands the old form can refuse it.  The
   geometry is correct.  Fix: parse `(version ...)` and emit the matching net /
   timestamp / layer form, or refuse to write a pre-10 board.

2. **New copper is written with four decimals, while the gate is integer nm.**
   `std::setprecision(4)` at `src/kicad.cpp:981` quantises a coordinate
   to 0.1 µm.  The exact clearance gate runs on the nm value, so a pair exactly
   on the limit can be written up to 50 nm closer and KiCad DRC can disagree
   with the router.  Fix: six decimals (KiCad accepts them), or round the nm
   coordinates to the same 0.1 µm quantum before the gate.

3. **Fanout is not cell-exact against a routing region.**  The fanout checks the
   pad, the stub midpoint and the via (`src/router.cpp:1373-1449`), but
   not every cell of the stub.  In a non-convex region (L-shape, poly with a
   notch) a short piece of the stub can leave the region.  The main pass and the
   commit are cell-exact.  Fix: call `cells_of_item` for the stub and require
   every cell to be inside the mask before pushing it.

4. **`zone.cpp` scans parentheses without quote awareness.**  `balanced` at
   `src/zone.cpp:30` and `xy_points` at `:116` count parentheses and
   match `(xy ` by substring, so a zone name with an unbalanced `(`/`)` can
   truncate the zone or mix points from two zones, silently dropping a pour.
   KiCad's own names are normally balanced, but a hand-edited file can trigger
   it.  Fix: share `kicad.cpp`'s quote/escape-aware `close_of` and parse the
   `Elem` tree instead of substring matching.

5. **`cluster_signature` ignores layer and radius.**  `src/router.cpp:1013`
   hashes endpoints and kind only.  Two front/back copies of the same run, or
   the same segment at two widths, share a `proven` key, so an “unreachable”
   verdict from one source cluster can suppress a retry of the other.  It cannot
   write illegal copper; it can leave a connection open that a retry would
   close.  Fix: mix `layer_mask` and `radius` into the hash and keep the full
   64-bit key.

6. **Prune's attachment test misses a mid-span-only connection.**
   `src/router.cpp` builds `ts` from the segment's own endpoints and
   from other items' endpoints that lie on it; a track that only crosses this
   segment in its middle is not a local attachment.  The final fix is the reach
   gate: each removal/trim is scored against both the copper-only partition and
   the copper+pour partition, so breaking a crossing or a plane path through
   the middle is rejected even when `ts` looks empty.  The endpoint test stays
   as a cheap cleanup heuristic.

7. **`via_dangling` 11 on Hades.**  These are one-track-layer plane drops.
   They are kept deliberately: the reach gate proves they are load-bearing (a
   pad loses its plane path in the copper+pour view).  KiCad's rule flags a via
   with a track on only one layer even when the zone thermal connects it.  This
   is a DRC-rule limitation, not a missing connection; removing the via would be
   wrong.

8. **`quote_string` does not escape control characters.**
   `src/kicad.cpp:212` escapes `"` and `\` only.  A net name containing
   a newline or tab is decoded from the file and re-emitted raw, producing a
   malformed KiCad node.  Normal names are unaffected.  Fix: escape
   `\n`, `\r`, `\t` and bytes `< 0x20`.

9. **The planner can emit a one-cell corridor for a source that is also a
   target.**  `src/planner.cpp:90-115` seeds every source cell at
   `dist = 0`, including cells that are also targets; the target scan then picks
   a source and the traceback produces a one-cell path.  The corridor mask is a
   hint, so the stage falls back to the full-board variant; no wrong copper is
   written, but the work is wasted.  Fix: skip targets that are sources, or
   require `path.size() >= 2`, and filter sources by `allowed_layers`.

## Not defects (recorded so they are not re-opened as bugs)

- Regions are xy-only (all layers) and `EXPR` is evaluated at cell centres:
  feature scope and raster resolution (≤ half a 50 µm cell), not wrong output.
- Directions are signed (`0` = east, `90` = south); `0,90` is a directed
  constraint.  Axis use is `0,180` / `90,270`, as documented.
- A KiCad 5 file has no `filled_polygon`; the router warns and ignores the zone.
  Treating the outline as solid copper was measured wrong (12 over-merged
  connections, 22 DRC opens), so refill-or-warn is the correct behaviour.
- The GPU declines `--net-layers`, `--permissive-via`, direction masks and
  region masks and the CPU computes them.  Correctness is preserved; the GPU is
  a speed path.
- `Hades` 11 unconnected is the honest residual of the current layout, not a
  false claim.  The earlier 9/254 build predates the same-net hole-to-hole gate.
- Back-side footprints and footprint-local zones are untested.  That is a test
  gap, not a proven defect.
- 60 mounting-hole shorts vs 56 on the original: 56 are inherited PTH overlaps.
  The 4 extra are **pending verification**, not yet classified as a router
  defect; each one needs a coordinate/object check against the original.

## Fix order

P0 (interoperability / keep-in correctness): writer version syntax, six-decimal
write, fanout cell check, zone quote-aware scanner.

P1 (latent wrong decisions / DRC quality): `cluster_signature`, prune mid-span
attachment, single-ended `via_dangling`, control-character escaping, planner
one-cell corridor.

P2: per-layer regions, back-side footprint and footprint-local-zone fixtures,
and the four extra mounting-hole shorts.

## Fixed on 2026-11-19

The nine confirmed defects above are fixed in the working tree and in the
delivered LLVM PGO+LTO binary.  A GCC build from the same source was kept
historically as `build/openpda-route-gcc.exe` and agreed on every
reference board's open count; GCC is **retired** as of 2026-11-19 and is no
longer a current gate or benchmark.  The same pass also fixed the defects found
by the four independent audits.

- **Writer syntax**: `ParsedBoard::format_version` selects KiCad 5 (bare layer
  atoms, numeric nets, no stamp), 6 (`tstamp`), 7-9 (`uuid`, numeric nets) and
  10 (`(net "name")`).  Verified by routing the v5 Hades board and loading the
  output with `kicad-cli pcb drc`.  **Six decimals** now preserve the nm grid.
- **`quote_string`** escapes newline/CR/tab and refuses other C0 bytes instead
  of emitting a malformed node.
- **Zone scanner**: quote/escape-aware `balanced`, `atom_of` and `xy_points`;
  KiCad 5 fills inherit the zone's `(layer ...)`; `keepout`/`is_rule_area` are
  direct children, not substrings.  A real GND zone whose property says
  "(keepout)" is no longer dropped.
- **NPTH with no copper layer** is kept as a net-0 all-layer hole; **gr_poly
  arcs** are refused instead of silently dropped; **Edge.Cuts inside a
  footprint** is refused instead of silently ignored.
- **Fanout** checks every grid cell of the stub and of the via against the
  region mask.
- **`cluster_signature`** mixes layer mask, radius, pad extents and drill.
- **Prune attachment** uses `touches` plus endpoint projections, so a crossing
  or a mid-span T-joint is an attachment.  The prune gate now recomputes every
  net pad-to-pad and reverts if any net opens; it no longer silently opens
  signal nets during a GND prune.
- **Via dangling** counts distinct copper layers (a plane island counts as its
  own layer), not the number of touching items.
- **Planner** skips a target that is already a source, filters sources/targets
  by `allowed_layers`, refuses a one-cell corridor, and does not count a pad or
  hole as free capacity.
- **Direction**: the field relaxed `u -> v` while the trace-back travelled
  `v -> u`, so an asymmetric mask (`--direction 0,90`) was enforced backwards.
  The field now checks the travel direction; `0,90` routes east/south and
  produces zero diagonal segments.
- **Trace-back fallback** can no longer invent an unpriced layer change or a
  via when `allow_via` is false.
- **Deadline** is checked before each parallel batch, not only inside it.
- **Field ladder**: the inline, extracted and parallel paths use the same
  "level-1 window covers the board" test, so `--threads 1` and the default no
  longer disagree about reachability.
- **`rip_forbidden`** keys are now (victim, ripper) on both insert and lookup;
  the A<->B cycle breaker actually triggers.
- **Hole-to-hole** is checked in fanout, repair, relayer, bridge, plan, pack and
  the scan that feeds them, including same-net holes.
- **Net ids**: a board with more than 254 nets is refused instead of truncating
  ids into the raster's `0xFF` conflict marker.
- **Unselected victims**: the commit guard counts victim nets, while a route
  that actually lands on a same-net plane is treated as an improvement (the
  cluster model does not include pours).  GND keeps its `99 -> 1` behaviour;
  a prune that opens any net is reverted.
- **CLI**: rejects an empty `--nets`, NaN/absurd `--time-budget`, signal width
  above power width, non-integral `--direction`, negative repair limits,
  overflowing rip/via costs and a wrapped `--gpu-min-area`; `--net-region`
  no longer splits an `EXPR` on `||`.
- **Region mask** is built once per xy plane and copied to every layer.
- **Board/report writes** go to a sibling `.tmp` and are renamed, so a failure
  cannot leave a truncated board.
- **GPU**: seeds accept the net's own fixed pads, via flags allow the net's own
  copper when no fixed pad is present, and `field_is_sound` mirrors that rule.
- **Raster**: `W*H` is checked for int overflow before allocation.

## Still open after the final pass (2026-11-19)

- **Hades dangling copper** is 1 `track_dangling` + 11-13 `via_dangling`
  (was 26 + 33; the bench prunes once more on the refilled board).
  `copperpour not_allowed` rule areas are masked out of the stored fill, and the
  post-refill prune reads the real fill.  The prune gate now builds reachability
  with the same-net pour islands as nodes and compares every pad's pad set and
  island set before/after each removal, so a piece that carries a pad's only
  plane path is rejected individually instead of the whole net being restored.
  The remaining vias are one-track-layer plane drops that the gate proves are
  load-bearing; KiCad's `via_dangling` rule still flags them even though the
  zone thermal connects them.  A whole pad-less, plane-less component (including
  a genuinely isolated single-layer via and its tracks) is removed by the
  component pass.
- **Hades mounting-hole shorts** (20-84 depending on the refill) are inherited:
  the 6.4 mm GND pad overlaps its own 0.8 mm no-net pads inside
  `MountingHole_3.2mm_M3_Pad_Via`.  They are not router copper.  Fix the
  footprint or add a DRC rule.
- **Back-side footprints and footprint-local zones** are now covered by
  fixtures, including the local-zone frame transform.  No known open issue.
- **GPU window parity is fixed (E0 closed, 2026-11-19)**; `--gpu` stays opt-in
  and default off.  Root cause: the occupancy-plane upload cache was keyed on
  `(address of the Grid object, Grid::version)`.  `version` restarts at 0 and a
  stack `Grid` can reuse the same address, so a fresh board could compute on the
  previous board's planes; the LTO/no-LTO difference was just stack layout.
  The cache now memcmps the staged host image against
  `occ/fixed/via_ok/via_ok_fixed/hist` on every hit, so `(address, version)` is
  only a hint.  Two more parity bugs were fixed: a zero-size rectangle
  (`x1 == x0`, a legitimate one-cell window) no longer widens to the whole
  board, and the seed filter now uses the derived inclusive cell window instead
  of the raw nm rectangle.  The GPU also refuses specs it does not implement
  (`allowed_layers != 0xFF`, `--permissive-via`, region `allow`, restricted
  `layer_dirs`, more than 8 layers) instead of silently differing.  The kernel
  and cubin are unchanged; `OPENPDA_GPU_KERNEL=blob|nvrtc|ptx` selects the path.
  `test_field_gpu` compares every cell across the full matrix (all edges and
  corners, 1x1/1xN/Nx1, partly off-board, non-cell-aligned, 2/4/8 layers,
  via/rip variants, delta 7/64, three kernel paths) and is green in both Clang
  profiles.  STM32 `--gpu --gpu-min-area 100000` reproduces the CPU P0 hashes
  exactly with 97 GPU fields and zero rejections; Hades GPU equals CPU on
  signals and GND with zero rejections.  Residual risk: the kernel caps
  distances at `FG_LIM` while the CPU uses `kDistInf`; reaching the cap needs
  >=429 maximum-penalty moves, and `field_is_sound` would reject and recompute
  on the CPU, so it cannot corrupt a board.
- **`score_board` clearance** was already pairwise: `geom::violations` takes
  the larger of the two explicit item clearances, with the board default only
  as the fallback.  A regression check now covers both items in a 0.1 mm class
  and the larger-explicit rule.


## Fix backlog (decided 2026-11-19)

Status: **all P0/P1/P2 items below are implemented in the final pass**.  The
original problem statements are kept so the next change can see what was at
stake; the final-pass section that follows records the code and the tests.

These are the unresolved items that are real fixes, in the order they should be
done.  Items not in this list are explicitly not router defects.

**P0 — behaviour or parameter correctness**

- **`first_nets` order**: the header promises "route these first, in this
  order"; `stable_partition` + `reorder_nets` currently destroys it.  Either
  honour the order or delete the field and its docs.
- **`score_board` clearance**: it counts violations with the board-default
  `rules.clearance`, not `needed_clearance` for the pair.  A per-net rule can
  make a legal commit look illegal (or the reverse) and trigger a wrong
  rollback.  Reuse the same pairwise rule as the commit check.
- **pack/LNS repair budget**: `revive_budget = repair_budget*2` and
  `revive(v, max(2, repair_depth))` ignore `repair_depth = 0/1` and the
  documented cap.  Pass the user's values through.
- **GPU upload cache after shutdown**: the function-local
  `uploaded_grid`/`uploaded_version` statics survive `gpu_shutdown()` and point
  at freed device memory.  Reset them in `free_bufs`/`gpu_shutdown`.

**P1 — interop and DRC quality**

- **Footprint-local Edge.Cuts**: flatten them with the footprint frame
  transform instead of refusing the board.  Until then, the refusal is honest
  but a real slotted connector footprint cannot be routed.
- **Dangling copper on Hades** (33 vias + 25 tracks): refresh the zone snapshot
  after late copper changes, or add a final prune that only removes pieces that
  do not change any pad-to-pad cluster count.  Quality only; connectivity is
  already protected by the prune gate.
- **Back-side footprint and footprint-local zone fixtures**: add a mirrored
  B.Cu footprint and a zone inside a footprint, then validate pad placement,
  zone layer/net resolution and the 328-pad disjointness check.  This is a test
  gap that may expose a real mirror/local-zone bug.

**P2 — speed path**

- **GPU self-check fallback**: fields are still sometimes rejected and
  recomputed on the CPU.  Either make `fg_prep`/the delta-stepping match the CPU
  exactly, or mark `--gpu` experimental and off by default.  No wrong copper is
  produced today because the self-check rejects the field.

**Not a router fix**

- **Mounting-hole shorts** (72-104 on Hades): the 6.4 mm GND pad overlaps its
  own 0.8 mm no-net pads inside the four `MountingHole_3.2mm_M3_Pad_Via`
  footprints.  Fix the footprint or add a DRC rule; the router never placed
  that copper.

## Final pass (2026-11-19): every backlog item fixed

### Behaviour and parameter correctness

- **`first_nets` order**: the old `stable_partition` preserved the difficulty
  order *inside* the ruin set.  It now ranks by the caller's list; a regression
  test routes `N2` before `N1` when the list is `{2,1}`.
- **`score_board` clearance**: `geom::violations` already used
  `max(a.clearance, b.clearance)` with the board default only as a fallback.
  The audit entry was stale; the regression check is the two explicit-class
  cases in `test_geom`.
- **pack/LNS repair budget**: `--repair-depth` and `--repair-budget` are passed
  through unchanged.  `repair_depth == 0` means free bridges only, as the
  header documents.
- **GPU upload cache**: `uploaded_grid`/`uploaded_version` moved into `Bufs`
  and `free_bufs()` resets them; `test_field_gpu` now shuts down, recomputes and
  requires a byte-identical field.

### Interop and DRC quality

- **Footprint-local Edge.Cuts**: `fp_line`/`fp_rect`/`fp_poly`/`fp_arc`/
  `fp_circle` are flattened through the footprint frame and become normal
  outline loops/cutouts.  `fp_curve` is still refused (a Bezier cutout is not
  modelled).
- **Footprint-local zones**: the zone parser now finds the containing footprint
  frame and rotates/translates its local polygon.  A fixture places a zone in a
  footprint at `(10,5,90)` and checks the expected board rows/columns.
- **Back-side footprints**: a B.Cu footprint fixture proves the parser applies
  the frame once and does not mirror a second time (KiCad stores the already
  flipped local coordinates in the file).
- **Dangling copper**: the prune gate is per-net at the end of the last cycle.
  Each removal is checked against the zone-aware reach signature (pads and
  same-net pour islands), so a pad cannot lose a pad or a plane path without the
  removal being rejected.  The pass loop also rebuilds the grid at the start of
  every pass, so a rejected path's hard `kOccConflict` walls live for that pass
  only and cannot block a later pass; the region-rejection branch restores its
  cells earlier because those paths are geometrically legal.  Hades went from
  26 + 33 dangling items to 1 + 11-13; the residual is the one-track-layer
  plane-drop rule (see above), not a prune miss.  A pad-less, plane-less
  component is removed whole by the final component pass.
- **Candidate batches**: pack candidates and plan batches are checked against
  one another for clearance and hole-to-hole before any board mutation.
  `relayer` and `repair_net` check their new vias pairwise and their new copper
  against the net's region mask.
- **`--net-layers`**: fanout, bridge and relayer now honour the net's allowed
  layer mask.  A test forces an SMD net to B.Cu and asserts no F.Cu fanout.

### GPU and robustness

- **GPU field parity (fixed, E0 closed)**: `fg_prep` takes `via_ok_fixed`,
  `allow_rip` and checks conflicts; the host uploads the fourth grid plane.
  The upload cache is content-checked, the window rule mirrors
  `compute_field_cpu` (zero-size and off-board rectangles included), and the
  seed filter uses the derived cell window.  The full cell-by-cell matrix is
  green under both Clang profiles.  See the GPU entry above for the root cause
  and the residual distance-cap risk.
- **`proven` key**: full 64-bit cluster signature (the old code truncated to
  32 bits, so two clusters could share an "unreachable" verdict).
- **`cluster_signature`** also mixes `clearance`.
- **`compute_net_field`** de-duplicates sources and drops targets that are
  sources, matching the decision path.
- **Histogram version**: direct `hist` writes in the pass loop bump
  `Grid::version`, so a cached GPU upload is invalidated.
- **Zone spans** reject non-finite or out-of-int-range polygons instead of
  casting undefined values.
- **JSON** report and plan-probe escaping handles control characters.
- **CLI** rejects out-of-range `--partition`, `--pack*`, `--lns` and `--plan*`
  values instead of letting an `int16` owner table or an index multiply
  overflow.
- **Final hole gate** counts only pairs where at least one side is new copper;
  an inherited mounting-hole or via pair in the input no longer makes the
  router refuse its own legal output.

### Performance

- `ItemIndex::query` uses a generation stamp instead of an O(k^2) `std::find`.
- `compute_field_cpu` answers own/fixed/conflict in one layer pass and skips
  the direction lookup when the mask is all eight directions.
- Build measured: **`-O3` is a regression on this workload**.  Clang 23.1.5
  `-O3` (with or without PGO/LTO, vectorisation or unrolling disabled) took
  **30.4-30.9 s** on s17 against **8.25 s** for `/O2` PGO+LTO; bare 4-layer was
  163 s against 44 s with identical 35 opens.  The delivered binary stays
  `/O2 /arch:AVX2 -flto` + PGO.  `/O3` is recorded here so it is not retried
  blindly.
- **P0 field early stop (2026-11-19)**: `FieldSpec::sources` lets the CPU
  Dijkstra stop when the smallest unsettled key is larger than the closest
  source cell.  Every production call site sets it; the caller's source scan and
  trace-back are unchanged.  Validated byte-identical against a full-field
  control on s17, bare, 17-open, STM32 signals/GND and Hades signals/GND.
  Relaxations: s17 220.8M -> 120.5M, bare 775.0M -> 396.2M, Hades signals
  331.6M -> 113.2M, Hades GND 346.4M -> 78.8M.  Delivered wall clocks are in the
  next section.

### Final measurements (delivered Clang 23.1.5 `/O2` PGO+LTO AVX2, P0)

- s17: 39 -> 29 opens, **5.33 s** (was 9.33 s before P0; the output SHA-256 is
  unchanged).
- bare 4-layer bench: 273 -> **28** opens, **17.31 s** (same-session pre-P0
  baseline was 28.55 s / 28 opens; SHA-256 unchanged).
- 17-open (`o20` input): 14 -> **7** opens, **0.61 s** (was 2.86 s).
- STM32 signals 48 -> 0, **0.55 s**; GND 26 -> 1, **1.04 s** (was 1.09 / 1.16).
- Hades full strip/refill signals+GND: **7 unconnected, 250 violations** in the
  delivered P0 run.  Pre-P0 runs measured 7 / 238 and 8 / 305 depending on the
  refill; the P0 run has the same violation classes and fewer dangling items
  (11 via + 1 track vs 33 + 25 in the 8/305 run).  Signals 160 -> 6 in
  **8.9 s** (was 20.2 s), GND 99 -> 1 in **6.4 s** (was 25.6 s).  Original
  board: 0 unconnected / 316 violations.  The remaining `shorting_items` are the
  inherited mounting-hole pads.
- **P0 exactness**: the early-stop and full-field binaries produced identical
  SHA-256 boards on s17, bare, 17-open, STM32 signals/GND, Hades signals and
  Hades GND.  A new `test_field_early_stop_matches_full` checks the chosen
  source cell/distance, every cell at or below that distance, and a sealed
  source.
- **Refill handling**: a `(zone ... (keepout (copperpour not_allowed)))` rule
  area is parsed as a keepout island appended after the copper islands, so the
  router's `zone_grid` masks stale fill there.  The Hades bench also runs a
  prune-only pass on the **refilled** board; it uses the real fill and removes
  pieces that are provably neutral.
- **Prune reachability**: `reach_model` returns two views of a net, the
  conservative copper-only partition (exactly what `open_of` reports) and the
  copper+pour partition.  `ReachSignature` compares every pad's reachable pad
  set and island set in both views before/after each removal or trim; a removal
  must preserve both.  The final component pass removes whole pad-less,
  plane-less islands, including a genuinely isolated single-layer via.  This
  closes the old "pad-to-pad cannot see a plane" gap without letting a
  plane-only path justify a copper removal that KiCad's refill could cut, and
  it removes the need to revert whole nets when one pad's plane path was the
  only thing at stake.  The remaining one-track-layer plane drops are kept
  because they are load-bearing.
- Determinism: the same input twice is byte-identical (SHA-256 match).
- Tests: geom 81, raster 120, kicad 97, router all (including three prune/plane
  fixtures), select 17, planner 21, region 23, field_gpu PASS under both Clang
  profiles (E0 closed); pytest 111
  passed / 15 skipped.




## 2026-11-20 cleanup audit (no new board defect)

- **`ItemIndex::append` same-size hazard (fixed).**  The append-only fast path
  accepted any span with the same item count and simply replaced `items_`.
  After a `swap`/copy of `board.items` that kept the count, the cached cell
  lists and bucket entries could describe the old items.  A same-size span is
  now accepted only when it is the same storage; otherwise `update()` falls
  back to a full `build()`.  The self-check covers the refusal and the rebuild.
- **`make_grid` layer-cell overflow (fixed).**  The guard checked `W*H` but not
  `L*N`, while `Grid::idx`, the heap and the distance plane are `int`.  A thick
  stack on a board just under the `W*H` limit could overflow `plane`; the grid
  now rejects `L*N > INT_MAX` before allocating, with a raster regression test.
- **Dead code removed.**  Unused `box_area` parameter/`NetJob` field, unused
  `compute_job_field` options parameter, an unused `Rules` in the self-check,
  and shadowing local names in the hole check/pack stage.  Behaviour is
  unchanged; the board hashes are the same.
- The remaining static-analyzer messages are the intentional `getenv` knobs and
  the `stage` value in the self-check, which is read only on failure.
- **Hades bench precision (fixed).**  `bench/hades_route.py` printed the
  per-phase seconds with one decimal, so `perf_bench.py` recorded 4.9/4.3 and
  could not resolve sub-0.1 s changes.  It now prints three decimals.

## 2026-11-26 Stage 5 N32 regression

- Scoped routing and companion cleanup now protect input copper outside the
  authorised scope. KiCad locks and explicit UUID protection are enforced
  throughout rip, repair, relayer and prune. The Rev F PB1 tests preserve every
  foreign copper object and yield zero opens after KiCad refill.
- An explicit `--copper-to-hole` minimum applies the actual NPTH drill
  geometry to candidate and write-time checks. The Rev F PB1 7x bottom-cost
  control reproduces two 0.2492 mm SW1 violations. The 0.2500 mm rule produces
  a legal candidate.
- Group lift and reroute write only after exact geometry, connectivity and
  configured endpoint path checks. The N32 replay covers rejection and a
  passing ADC3 candidate, plus KiCad refill, DRC and schematic parity.

## 2026-11-26 Stage 5 global topology limits

- An unreachable verdict from the topology probe is scoped to its named
  raster and authorisation policy. The report separates a reached budget,
  unrepresented terminals and unsupported routing rules from that verdict.
- Axis-aligned cuts give necessary capacity bounds for the raster. Coarse
  corridors can merge disconnected interiors and need fine realisation.
  The binary selector proves an optimum only within its generated set
  when the bounded search finishes.
- The archived N32 D1 input still has two target signal opens after the
  global planner. The sole realised destructive candidate was rejected
  and the baseline KiCad counts were preserved.
  [N32 topology experiments](PLAN_STAGE5.md#原路线的图论实验)

## 2026-11-26 Stage 5 closeout

- Connected tile components now reject false joins between isolated exits.
  A directed test also verifies that one-way moves survive contraction.
- Shared branch pricing uses one resource across a batch, while actual
  edits retain per-object permissions. The D1 split test verifies equal
  branch price when the file representation splits one segment in two.
- The original D1 single-stage limitation remains visible in its control.
  The scoped group and connected-planning recipe closes both target opens
  with the same inherited KiCad counts. [Closeout](PLAN_STAGE5.md#开发备忘收尾)
