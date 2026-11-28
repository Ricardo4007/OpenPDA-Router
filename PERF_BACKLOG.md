# Router performance backlog and working rules

## Tenfold runtime exploration (2026-11-27)

The starting point is commit `cd952181468720ec6c84ee51c4e25eba9801d9bd`
and its mixed-PGO release `F4531B7D…`, archived as
`build/openpda-route-release-cd95218.exe`. Measure the four standard CPU phases
on fixed inputs. For each paired round, divide the sum of the four control
times by the sum of the four candidate times. The tenfold target is 10.0
on the median of these ratios. Report every phase alongside the aggregate.
Each process starts from its input board. KiCad preparation and DRC are
timed separately from the router. Preserve the routing graph, edge costs,
source selection, commit order, traceback decisions, board bytes and all
non-timing report fields.

The four archived runs of this release give a median combined runtime of
23.22 s and a target of 2.32 s on that measurement window. Field time sums
over workers. An upper bound on field wall time in these runs is the smaller
of that sum and the wall time in the ordinary passes plus stitch. Under the
fixed-cost assumption for all other work, making field compute ten times
faster gives an optimistic median aggregate ceiling of 4.57×. Even removing
the entire field cost gives 7.58×. Hades GND alone spends at least
2.46–2.83 s outside field compute, including about 0.80–0.89 s in prune.
These bounds motivate experiments in connectivity and geometry as well as
the field engine. Actual comparisons use a contemporary, interleaved control.

The first trials cover integer queue layout, planar AVX2 relaxation, lazy
row cost preparation, exact word-parallel wavefronts, per-item pour
membership and incremental same-net connectivity. Record results and
acceptance decisions in [the tuning log](PERF_TUNING_LOG.md).

Round two measured changed-boundary octile transfers on 8×8 tiles, selective
prune graph updates, and the cost of constructing field sources. Only 6.66%
of macro activations qualified for sparse transfer-row reuse. The retained
work instead removes dominated neighbour relaxations, reuses contact information
within a prune round, and counts reachable cells directly on eligible, proven
unreachable final stitches. [Second-round data](PERF_TUNING_LOG.md#tenfold-exploration-second-round-2026-11-27)

Round three extends exact counting to eligible failed window picks. It
rechecks the original seal and keeps numeric distances for successful
traceback. Other trials cover equal-key queue draining, prefetch, row
preparation, zero-distance seeds, and parallel layer bands. [Third-round data](PERF_TUNING_LOG.md#tenfold-exploration-third-round-2026-11-27)

Round four keeps the first through-via offer at each coordinate and caches
the scanline runs of recurring pad and via geometries. The follow-up
implemented cross-field distance repair on both GND phases. Its remaining
costs include finding invalid labels, scanning the effective graph, and
reproducing tentative labels just beyond the early-stop distance. The
measured breakdown is in the [fourth-round log](PERF_TUNING_LOG.md#tenfold-exploration-fourth-round-2026-11-27).

Round five adds an opt-in CPU search, `--focused-field`, under the owner's
quality gate. A lower bound on the cost of leaving a smaller window
certifies the result before traceback. The benchmark requires identical
board bytes, opens and routing outcomes. The focused mode records its
actual settled-cell count; default-mode comparisons still require all
non-timing fields to match. [Fifth-round data](PERF_TUNING_LOG.md#tenfold-exploration-fifth-round-2026-11-27)

Round six extends the focused search to widely distributed terminal sets.
It uses tile-distance lower bounds from both ends and verifies the price
of every way to leave the trial. A separate full-board exclusion proof
avoids constructing the target field for a small disconnected source
component. [Sixth-round data](PERF_TUNING_LOG.md#tenfold-exploration-sixth-round-2026-11-28)

Round seven reduces the cost of preparing terminal tiles and cleaning up
copper after routing. The focused field retains the same seeds and field
work as round six. Prune revisits nets with accepted edits and uses the
spatial index on large nets. The per-net connectivity and island checks
still decide each change. [Seventh-round data](PERF_TUNING_LOG.md#tenfold-exploration-seventh-round-2026-11-28)

Round eight tests portability across board identities, grid pitches, layer
counts and unequal planar prices. A weighted window uses the minimum
physical-layer multiplier to bound every candidate path. The disconnected
component proof uses the maximum multiplier when bounding a finite
witness. These conditions depend on the routing request. The four-phase
speed claims cover the two pinned inputs and the stated flags.
[Applicability and measurements](PERF_TUNING_LOG.md#eighth-round-applicability-and-weighted-layer-costs-2026-11-28)

Focused CPU search is now the delivery default. A contemporary four-phase
panel put 87% of router wall time in the pass loop. The remaining tenfold
budget favors experiments on Hades signals precompute and the Hades GND
serial connection loop. Compare them under the exact board and outcome
gates. [Default-mode timings and projections](PERF_TUNING_LOG.md#focused-cpu-default-and-remaining-headroom)

## 2026-11-27 research memo and execution scope

The control for this investigation was the 2026-11-26 delivery
`5DB4F6FE2EEA8B9F9ABA29040066B4E763B9FB51B803B66EEB93E79294CC3590`.
Its N32 profile was `F47D315F07D0F88F7E70C0143C42F4B7FC1FE438C9CA485F40DC963BEE0DFB37`.
We checked 104 phase outputs and their routing counters against the stable
STM32 and stripped Hades inputs. The table gives the median of four paired
changes in router wall time. Each GND phase started from the same signals output.

| Candidate | STM32 signals | STM32 GND | Hades signals | Hades GND |
|---|---:|---:|---:|---:|
| Reject a neighbour whose lower bound cannot improve its distance | −9.2% | −9.1% | −15.4% | −5.0% |
| Use a membership bitmap to filter large target lists | +1.2% | −4.9% | +4.5% | −11.6% |
| Retain radix bucket capacity after redistribution | +6.8% | +4.8% | −1.4% | −1.2% |
| Specialize the loop for common routing rules | +1.5% | −0.3% | −5.9% | −0.1% |

The Hades GND control varied substantially across rounds. Clang discarded
profile counts for edited functions. Retrain the neighbour precheck, measure
the bitmap on large source/target lists, and use paired whole-phase measurements
before selecting a delivery. Defer the bucket and common-loop variants on this
evidence. The bucket change also raised median Hades GND peak working set by
about 7 MiB.

In Hades signals, 12 stitch searches exhausted the field. A bounded source-side
walk in a more permissive graph exhausted 9 components of 55–152 cells without
finding any target. The normal solver settled 27,543,579 cells in those 9 calls
and spent 1.588 s. All 12 probes together took 3.1 ms. An enabled shortcut
changes actual field-work counters, so verify it separately from the default
exact-output and counter gate. Reaching the walk limit must run the ordinary
field. In Hades GND, serial source exclusion and its setup took 1.31 s over
116 attempts and 20.15 million retained targets.

In the archived N32 genetic replay, 13 genomes produced seven distinct boards.
Repeated hashes had identical KiCad DRC summaries. Test reuse within one search
and its fixed project context, retaining each genome's authorisation and path
checks. N32 is a functional replay. Performance decisions use STM32 and Hades.
Detailed observations are in the local `build/perf-deep-1795702280741/findings.json`.
Implementation decisions and delivery gates are in [the tuning log](PERF_TUNING_LOG.md).

## 2026-11-20 campaign record

Companion log:
`PERF_TUNING_LOG.md`.

Delivery at campaign close: `openpda-route.exe` SHA-256 `93CA0539...` (E0+E1+A1+C1+B1+E4+B2+A7+A5+B4+C7+C8+A6+A8+C4+C2 append+C3+C6+A3),
frozen profile `6A43837F...`.  Status: **exact-only campaign complete** — every
exact item has been attempted.  Accepted: E0/E1/E4 retrain/E5/E6/E8/E9/E10,
A1, A3, A5, A6, A7, A8, B1, B2, B4 (exact, not credited), C1 (no wall win),
C3, C4, C6, C7/C8 (cleanup, not credited), C2's append path.
Rejected/reverted: A2, A4, B5, B6, C2 dense, C5, E3, E4 outlining.  E2 is not applicable on the two benchmarks (peak RSS 28.5-164.6 MB
vs 256 MB).  B3 is not exact without a stronger certificate and is not
attempted.  **D1-D4 are excluded by the owner's quality red line** and need
explicit approval.
**D1-D4 are excluded by the owner's quality red line** (see section D); they
are not part of "try all" and need explicit approval.
**D1-D4 are excluded by the owner's quality red line** (see section D); they
are not part of "try all" and need explicit approval.

Already landed before this backlog: the P0 field early stop (exact) and the
clearance-rejection wall decision.  Their measurements and quality gates are in
the log; the items below are the remaining work.

## 0. Hard rules

1. **Quality is the first gate.**  A change is accepted only when:
   - **exact**: the board is byte-identical (SHA-256) on the two benchmark
     boards, with the same opens and the same DRC classes; or
   - **gated**: opens do not increase, DRC errors do not increase, router-created
     violations do not increase, and the A/B is written to the tuning log.
   "Faster" never overrides "worse board".
2. **Clang only.**  The supported build is Clang 23.1.5 `clang-cl`
   `/O2 /arch:AVX2 /MT -flto` plus PGO, produced by
   `build/build_llvm.ps1`.  GCC build scripts, GCC PGO, GCC binaries and
   GCC-vs-Clang comparisons are **retired**.  Do not update, benchmark, or fix
   GCC.  Historical GCC numbers in old documents are historical only.
3. **Two benchmark boards only.**  Performance decisions use the
   `cmiv-stm32f103c8` STM32 reference and
   `tests/hades/HadesMicro/HadesMicro.kicad_pcb`.  s17, bare 4-layer and 17-open
   are retired from performance decisions; they may be used only as correctness
   smoke tests.
4. **GPU window parity is a correctness P0.**  The `--gpu` window path must be
   fixed thoroughly before it is called supported.  The CPU fallback/self-check
   protects quality, but the backend must not silently reject fields.  Closed
   2026-11-19 (see E0); keep the full cell-by-cell matrix green.
5. **Every performance change gets a log entry** with build hash, board, phase,
   command, wall, opens, DRC, board SHA-256, quality class and verdict.  Use two
   build tiers:
   - **Dev screening**: both sides built with `build_llvm.ps1 -SkipPgo`
     (O2+LTO, no PGO).  It is fast and, with `/Brepro`, byte-reproducible, so
     layout noise is minimal.  Good for direction/first A/B of algorithmic and
     structural changes.
   - **Delivery gate**: both sides built with the frozen PGO+LTO profile.
     Every final exactness/performance claim and every "accepted" entry uses
     this tier.
   Never mix tiers in one A/B (`-SkipPgo` vs PGO): A1 measured PGO alone at
   ~7-10%, so a mixed comparison hides or invents a win.  PGO training is the
   expensive step; `-SkipPgo` already skips it.  Layout/inlining changes (E4
   outlining) must be judged in the delivery tier because PGO changes the
   decision.  A dev-tier loss is not a rejection if counters show real work
   removed; re-check it in the delivery tier.
6. **Parallel work may use subagents by lane**, but shared files have one writer
   at a time.  Nothing merges without the quality gate.
7. **Delivery builds are reproducible.**  The link uses `/Brepro`; a
   `-SkipPgo` build is byte-identical across object directories, and a PGO
   build is byte-identical only with the same frozen profile
   (`build_llvm.ps1 -Profile <profdata>`).  Record the profile hash with the
   binary hash; a retrain is a new profile and a new delivery entry.

## 1. Benchmark definitions

### 1.1 STM32 (2-layer reference)

- Reference design: `cmiv-stm32f103c8`, STM32F103C8T6 breakout, 2 layers,
  49.05 x 34.05 mm outline.
- **Pinned fixture (`tests/stm32/`, done 2026-11-19)**:
  - Router input: `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`
    SHA-256 `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E`.
  - Raw reference: `tests/stm32/cmiv-stm32f103c8.kicad_pcb`
    SHA-256 `DF7ECE4E0B633ED6FECAFBC9C35E1AD7482B6991E0D53C88D8E6773254DB20B7`.
  - Prepared routed reference: `tests/stm32/cmiv-stm32f103c8-routed.kicad_pcb`
    SHA-256 `0860106BBF5D83F9C9C63CFB74EE279C735E6060021BAFE1E391A081D46DC901`.
  - Provenance and regeneration commands: `tests/stm32/README.md`.
- Phases: `signals` on the bare board, then `gnd` on the signals output.
  Default rules; no `--fanout` unless a variant explicitly says so.
- DRC: `kicad-cli pcb drc --refill-zones --format json` (KiCad 10.0.8) with a
  project written by `bench/make_project.py` using the design's default
  netclass (0.2 mm clearance, 0.2 mm track, 0.6/0.3 mm via).  Record
  unconnected, errors, warnings and total violations by class; count the 28
  `lib_footprint_mismatch` warnings (missing footprint libraries) separately
  from router-created copper violations.

### 1.2 Hades Micro (4-layer, plane-aware)

- Board: `tests/hades/HadesMicro/HadesMicro.kicad_pcb`
  SHA-256 `7265FC8B3A9F1D244AAEB9A458F27F0B586F7F758EF02F9084EEC0352CC5D26C`.
- Driver:
  `python bench/hades_route.py --board tests/hades/HadesMicro/HadesMicro.kicad_pcb --out-dir <dir> --router build/openpda-route.exe --close-rounds 1`
- Rules: `--clearance 0.15 --track-width 0.25 --via-diameter 0.8
  --via-drill 0.4 --hole-to-hole 0.25 --edge-clearance 0.5`.
- Record: signals opens/time, GND opens/time, final DRC unconnected/errors/
  violations, board SHA-256.  The kicad-cli refill is not byte-stable; record
  the DRC numbers and the input hash in every entry.

### 1.3 Build profiles

- Delivered: `build/openpda-route.exe` (Clang PGO+LTO).
- A/B control: `build/openpda-route-dev.exe` (Clang `-SkipPgo`, same
  source) or a second PGO binary; record the SHA-256.
- Tests: Clang build with LTO on.  A no-LTO diagnostic build is not a supported
  release profile; its `test_field_gpu` window failure is tracked in E0.

## 2. Backlog

Status values: `open`, `in progress`, `blocked`, `done`.  Quality values:
`exact` (byte-identical required) or `gated` (A/B required).

The s17/bare/17-open numbers in the evidence lines below are historical
design-time measurements used to size the work; they are **not** acceptance
benchmarks.  Acceptance is always measured on STM32 and Hades.

### A. Field hot loop (exact)

**A1. Remove the per-pop integer divisions.**
- Evidence: `compute_field_cpu` does `layer = u / N`, `rem = u % N`,
  `ux = rem % W`, `uy = rem / W` for every popped cell.  bare has ~396M pops.
- Method: magic-number division for `N` and `W`, or a precomputed
  `layer_of[u]` byte plane plus `coord_of[rem]` table.  Keep `Grid::idx`
  unchanged.
- Expected: 10-25% of field time.
- Acceptance: SHA-256 identical on both boards; field stats equal.
- Files: `src/field_cpu.cpp`, `include/openpda/field.hpp`.
- Status: **done 2026-11-19, accepted exact.**  `FastDiv` multiply-shift
  (proof and machine check in the log).  PGO-vs-PGO medians: field_seconds
  -10.7% / -9.3% on STM32 signals/GND and -14.5% / -9.4% on Hades at
  `--threads 1`; default-thread field time -5.3% to -9.9%.  All four board
  SHA-256 are identical to E1, relaxations equal.  `field_is_sound` keeps plain
  division as an independent validator.  The fast path is proven for
  `n < 2^31` and falls back to `/` if the real bound fails; full 32-bit
  exactness would need the Granlund-Montgomery carry variant (not needed).

**A2. Replace the per-cell via layer scan with per-cell guard planes.**
- Evidence: every pop scans `L` layers and reads `occ/fixed/occ` for
  `any_own/any_fixed/any_conflict`; 4-layer boards pay 12 reads per pop.
- Method: maintain `fixed_any[N]` and `conflict_any[N]` in `Grid` (updated by
  `build`/`mark`/poison), keep `any_own` lazy; skip the block when `allow_via`
  is false or `via_ok` already decides.
- Expected: 5-15% of field time.
- Acceptance: SHA-256 identical; `test_field_gpu` and router tests green.
- Files: `include/openpda/raster.hpp`, `src/raster.cpp`,
  `src/field_cpu.cpp`, `src/field_gpu.cpp` (upload parity).
- Status: **done 2026-11-20, exact but rejected and reverted.**  The guard
  planes work and pass every equivalence test, but the real algorithmic effect
  is only +2.4-3.8% on L=4 and -0-3% on L=2 (net about -0.12 s over four
  phases), and the delivery tier regressed +9.2% on both STM32 phases because
  editing `compute_field_cpu` invalidates its frozen-profile counts (clang
  discards up to 3.9e10 counts) and LTO moves the non-field code.  Dev tier was
  mixed (+3.0%/+2.1% STM32, -2.1%/-0.9% Hades).  Reverted; the restored tree
  reproduces the B2 dev and delivery binaries byte-for-byte.  Do not re-apply
  without a retrain and a delivery-tier win; the 12-read premise overcounts
  because clang already CSEs the duplicate `occ` read, so the scan is 2L bytes,
  not 3L.

**A3. Pack `occ/fixed/hist` into one cell record.**
- Evidence: each `relax` edge reads 2-3 separate random planes; a 4-byte
  `Cell{occ, fixed, hist}` removes two cache streams.
- Method: struct-of-arrays to array-of-structs, or a packed 32-bit word with
  helpers; keep the GPU upload format documented and unpack on upload.
- Expected: 10-20% of field time; structural.
- Acceptance: SHA-256 identical on both boards; all raster tests.
- Files: `raster.hpp`, `raster.cpp`, `field_cpu.cpp`, `field_gpu.cpp`.
- Status: **done 2026-11-20, accepted.**  `Grid` stores `L*N` packed u32 cells
  (`occ` 0-7, `fixed` 8-15, `hist` 16-31); `CellLane`/`CellLaneRef` keep the
  old `grid.occ[i]` syntax for tests/planner, while field/raster use the
  packed accessors.  GPU upload unpacks into the existing raw image once per
  change; the E0 cache proof uses a packed host shadow.  New
  `test_packed_cell_lanes` and `test_packed_field_matches_three_plane` (12
  field configurations vs an independent three-plane Dijkstra).  Delivery
  A/B: STM32 signals -2.75%, GND -5.65%, Hades signals -4.87%, GND -3.08%;
  net -0.47 s; A/A noise 0.2-1.4%, so the win is 3-6x noise.  The 10-20%
  expectation was too high: the old planes were already 4 bytes/cell, so the
  win is fewer random streams (via scan 2L -> L loads), not a smaller footprint.
  RSS +4% on STM32 signals, <=1.3% elsewhere.

**A4. Use a window-local distance buffer.**
- Evidence: `dist` is always `L*N`; local fields touch a small window but pay
  the full fill and cache footprint.
- Method: allocate only the window rectangle (plus a one-cell `kDistInf`
  border); trace-back/source scan use a `DistView` with origin/stride.
- Expected: 5-15% on local fields; more on plane drops.
- Acceptance: SHA-256 identical; partial-window and sealed-source tests.
- Files: `field_cpu.cpp`, `router.cpp` (trace-backs), `field.hpp`.
- Status: **rejected 2026-11-20: exact, but 2.5-5.9% slower on every phase.**
  The level-0 window is 62-89% of the plane on these boards, so only 11-38% of
  the fill traffic is removable: at most ~193 ms of 12.28 s summed field time
  (~1.4% of wall).  The per-pop window->storage mapping (two extra imuls plus
  coordinate subs on 100-180M pops) costs more than that; dev A/B
  +2.9%...+5.9% wall, 8-20x the A/A noise.  The exact `DistView`
  implementation was reverted; the pristine tree rebuilds the A3 dev and
  delivery binaries byte-for-byte.  It did cut peak RSS 33-49% on the signals
  phases, so it is the verified mechanism if E2's memory goal ever outranks
  wall speed; it is not a speed win.

**A5. Replace the per-pop source bbox + binary search with a source flag.**
- Evidence: after P0, every pop checks the source bbox and may binary-search;
  GND/short fields are fine, large source clusters pay it.
- Method: a per-field bitset (plane/8 bytes) or a generation-stamped byte plane
  reused per worker; set only source cells.
- Expected: 3-8% of field time.
- Acceptance: SHA-256 identical; early-stop fixture.
- Files: `field_cpu.cpp`.
- Status: **done 2026-11-20, accepted.**  Per-worker `thread_local` bitset +
  bbox prefilter; the bitset pointer is hoisted out of the pop loop.  Hades GND
  is the win: about -6% to -7% wall / -10% field in a clean window (a loaded
  window measured -14%, not quoted); other phases neutral, STM32 slightly
  positive.  Four board hashes and `field_relaxations` identical.
  **The frozen E4 profile distorts this change** (`compute_field_cpu` hash
  mismatch); install it only with the retrained profile `openpda-b1.profdata`
  (`8F5F5614...`) and the `F9B5D7EF...` delivery.  Added a duplicate/out-of-range
  source fixture.

**A6. Pool `RadixHeap` and distance buffers.**
- Evidence: each field constructs 33 bucket vectors with `reserve(1024)`
  (~264 KB) and each precompute job allocates a full `dist`.
- Method: per-worker reusable heap/buffer with a cap; keep the public field API
  unchanged.
- Expected: 0.3-1 s on bare; lower peak memory churn.
- Acceptance: SHA-256 identical; peak RSS measured.
- Files: `field_cpu.cpp`, `router.cpp` (precompute/repair pools).
- Status: **done 2026-11-20: heap pool accepted; distance-buffer pool
  rejected.**  One `thread_local RadixHeap` per worker, `clear()` resets all
  33 buckets/size/last; a negative-control test (partial clear) fails four
  tests, so the reset is guarded.  The `DistPool` half was exact but raised
  Hades signals peak RSS 163 -> 267 MB (+63%) with no wall win, so it was
  reverted.  Heap-only RSS is neutral; the win is part of the Batch 2 package.

**A7. Remove the duplicate `dist` fill.**
- Evidence: `precompute`, `repair_net`, `field_candidate` and
  `compute_net_field` fill `dist` with `kDistInf`; `compute_field_cpu` fills it
  again.  bare does ~9 GB of redundant writes.
- Method: allocate uninitialized/pooled buffers and let `compute_field_cpu` own
  the single fill.
- Expected: 0.2-0.8 s on bare; memory bandwidth.
- Acceptance: SHA-256 identical; ASan/UBSan clean.
- Files: `router.cpp`, `field_cpu.cpp`.
- Status: **done 2026-11-20, accepted.**  `DistPlane` (uninitialised owning
  buffer) + `compute_field` as the single writer.  Exact; dev -0.3% to -2.9%
  wall, delivery net -0.4% to -2.6%.  The uninitialised-read contract is
  documented; it was verified by inspection and the full suite/board hashes,
  not by MSan (unavailable in this clang-cl/Windows toolchain).  `field_seconds`
  can rise on precompute-heavy phases because first-touch page faults move
  inside the timer; wall is the honest total.

**A8. Precompute target/source coordinates once.**
- Evidence: the seed loop does `t / N`, `t % N`, `% W`, `/ W` per target, and
  target lists are rebuilt for every field.
- Method: a compact `{layer, x, y, index}` target list per attempt, or use the
  A1 fast-div helpers.
- Expected: 1-3% on plane-heavy fields.
- Acceptance: SHA-256 identical.
- Files: `router.cpp`, `field_cpu.cpp`.
- Status: **done 2026-11-20, accepted, work removed.**  The seed loop already
  used the A1 fast dividers; the remaining per-target `% N`, `% W`, `/ W` were
  in `certify_sealed`, which runs on every field.  It now uses the same proven
  `FastDiv` pair and skips the split entirely when the window covers the board
  (level-2 and every GND/plane field).  Seed set/order unchanged; four board
  hashes identical.  The single-item wall delta is inside the machine noise
  (+0.3% to -6% across phases), so it is accepted for removed work and the
  package win, not credited alone.

### B. Compute fewer fields (exact)

**B1. Skip `proven` and `ripped_nets` in `precompute`.**
- Evidence: `precompute` computes the first-source field for every net in the
  batch, then the serial loop discards it when the key is `proven`; discarded
  fields are not counted in `field_seconds`.  s17 pass 2/3 close 0 routes but
  cost ~5 s serial.
- Method: compute `job.key` before building targets/sources, check `proven` and
  `ripped_nets`, return early; add `wasted_fields`/`wasted_seconds` stats.
- Expected: 2-3 s serial on s17; CPU/power on all boards; smaller wall gain in
  parallel.
- Acceptance: SHA-256 identical; report fields/relaxations unchanged for
  consumed fields.
- Files: `router.cpp` (`prepare_job`, `precompute`), `router.hpp`.
- Status: **done 2026-11-20, accepted exact.**  `prepare_job_source` builds the
  key before the cell lists; the worker skips `ripped_nets` and `proven`
  (insert-only sets) before `dist.assign`/`compute_job_field`.  Removed 62/62
  wasted fields on Hades signals (1.751 s field CPU / 1.161 s precompute wall)
  and 4/4 on STM32 GND (0.146 s / 0.149 s).  Paired PGO A/B: Hades signals
  -10.2% wall, STM32 GND -10.4%, net -0.52 s over four phases.  Four board
  hashes, opens, DRC classes, `fields` and relaxations are identical.  The
  phases with no waste showed PGO layout noise (same source -> three binaries);
  E4/E7 must make the profile reproducible.  Mutable predicates (`open_of`,
  cluster count) are deliberately not skipped.

**B2. Certified sealed-window termination.**
- Evidence: s17 has 49 unreachable attempts and 44 level-1/2 fields; a failed
  search still widens three times.
- Method: after an exhausted field, if no reachable cell touches a window edge
  that is not a board edge, the component is sealed; skip level 1/2.  If it
  touches, widen as today.
- Expected: 20-40% of failed-field time on plateau boards.
- Acceptance: same `best_cell/best_d` and SHA-256; add a sealed-window test.
- Files: `router.cpp` (all three ladders), `field.hpp` (report boundary touch).
- Status: **done 2026-11-20, accepted exact.**  `certify_sealed` (field_cpu)
  checks the two preconditions (all sources inside the window, no passable
  target outside) and then whether the reachable set touches a non-board
  window edge; the certificate is published by `compute_field` for both
  backends from the returned `dist`, so CPU and GPU flags agree.  All three
  ladders stop after a sealed level-0 exhaustion.  Counters `sealed_fields`
  and `widened_fields_skipped` are in the report.
  Delivery-tier paired medians: STM32 GND -5.2%, Hades signals -8.4%
  (Hades signals: 16 sealed fields / 24 levels skipped); dev tier agrees
  (-5.2% / -9.9%).  Four board hashes, opens and DRC classes identical;
  relaxations drop only on the skipped ladders (STM32 GND 21.38M -> 19.16M,
  Hades signals 128.29M -> 117.47M).  Fixtures cover sealed/non-sealed/caged
  cases, including diagonal and via edges.

**B3. Target-centered level-0 window.**
- Evidence: level 0 uses the union bbox of the source cluster and all target
  clusters; on GND the giant target cluster/plane makes it nearly the board.
- Method: source box + nearest target item box + margin; grow only when the
  reachable set touches a non-board window edge.  Without the boundary test this
  is a heuristic, not exact.
- Expected: smaller fill/seed and shorter searches; mostly GND/plane fields.
- Acceptance: certified version SHA-256 identical; heuristic version gated.
- Files: `router.cpp`, `field_cpu.cpp`.
- Status: **not attempted under the quality red line.**  A smaller window can
  reach a source through a *non-shortest* path that leaves and re-enters the
  window; the B2 sealed certificate only covers exhausted fields, so it cannot
  certify that the reached path is the shortest.  The heuristic version is
  gated and therefore out of the exact-only campaign; a future exact version
  needs a lower bound proving no shorter path leaves the window.

**B4. Stop a `--no-rip` pass after a zero-route pass.**
- Evidence: a pass with 0 routes and 0 rips leaves board and hist unchanged;
  pass N+1 is identical in additive mode.  s17 pass 2/3 are both zero.
- Method: `if (!allow_rip && routes_this_pass == 0 && ripped_this_pass == 0)
  break;`
- Expected: one pass on s17/Hades signals; small.
- Acceptance: SHA-256 identical on both boards.
- Files: `router.cpp` pass loop.
- Status: **done 2026-11-20, accepted.**  Guards against the other state
  changers (`relayer_blocker`, `reorder_nets`, `hist_decay`).  At the benchmark
  commands the stagnation limit already stops on the same pass, so the effect
  is zero; with `--stagnant 10` it stops 7 passes earlier with an identical
  board.  Not credited as a wall win.

**B5. Reuse setup across `--cycles`.**
- Evidence: cycles re-enter `route()` and rebuild `make_grid`, `build`,
  `zone_grid`, styles, clusters and fanout.
- Method: make cycles an inner loop that resets only grid/hist/clusters/board
  state; preserve the exact state reset.  If the reset cannot be proven
  identical, keep the current recursion.
- Expected: 0.5-1 s on bare cycles; smaller on Hades.
- Acceptance: SHA-256 identical for cycles=1/2; cycles stats additive.
- Files: `router.cpp`.
- Status: **rejected 2026-11-20: not proven.**  The measured ceiling is 0.043 s
  of setup per Hades-signals cycle (~0.6%); the rest of a cycle is real
  routing.  An inner loop would have to reset grid/hist/version, zone_grid,
  region masks, styles, ItemIndex, clusters/pad flags, fanout, proven,
  rip_count/rip_forbidden, poison, best_items/best_score and the deadline
  rebasing, plus the parent/nested `prune_dead`/`changes` gates.  One missed
  item silently changes the board; the recursion is kept.

**B6. Reuse `repair_net`'s distance buffer.**
- Evidence: every `repair_net` allocates and fills `L*N` (14.6 MB on s17).
- Method: a per-call scratch buffer owned by the caller or a pool; no behavior
  change.
- Expected: allocator/memory only; 10-50 ms.
- Acceptance: SHA-256 identical.
- Files: `router.cpp`.
- Status: **rejected 2026-11-20.**  A7 removed the fill this item existed for;
  what remained was one `VirtualAlloc`/free per `repair_net` (sub-ms), while a
  persistent buffer raises steady-state RSS by one full plane.  Reverted.

### C. Non-field exact

**C1. `clusters_of` uses the spatial index.**
- Evidence: `clusters_of` is O(m^2) per refresh; GND has ~500 items and 102
  commits.
- Method: for each member, query `ItemIndex` with its bbox, test `touches`, and
  union-find; keep the exact same join predicate.
- Expected: 0.2-0.5 s on GND; improves prune and every commit.
- Acceptance: identical cluster partition on fixtures and boards.
- Files: `router.cpp`.
- Status: **done 2026-11-19, exact, no measurable wall win.**  The whole
  function costs <=35 ms per benchmark run (STM32/Hades), so the 0.2-0.5 s
  premise was wrong; `clusters_of` refreshes average 20-27 items, not ~500.
  Interleaved A/B medians are within noise (+0.01 to +0.06 s, some negative).
  Kept as a scalability/cleanup change: a 380-item net refresh is 7.2x faster
  in the microbenchmark, and `test_cluster_index_partition` guards the exact
  ordered partition.  Do **not** quote it as a wall-clock speedup.  The
  implementation trusts that the index matches the current items; every
  existing append/rip site rebuilds before `clusters_of`, but a future mutation
  without a rebuild would break the new path (the pairwise loop would not).

**C2. Dense/append `ItemIndex`.**
- Evidence: `ItemIndex` uses `unordered_map<uint64, vector>` and rebuilds per
  commit.
- Method: dense 2D bucket array over board dimensions; append-only fast path
  for commits, full rebuild on rip/rollback.
- Expected: 0.1-0.3 s; simpler queries.
- Acceptance: SHA-256 identical; exact-check tests.
- Files: `router.cpp` (`ItemIndex`).
- Status: **done 2026-11-20: dense bucket rejected, append fast path accepted.**
  The dense rectangle is 4.6-12x faster at index build but slower overall
  (Hades GND +1.3% reproducibly; the bucket rectangle's footprint/clear costs
  more than the saved hash work), so it was removed.  The append path is kept
  because C3's cell cache needs it: removing append costs +6.1% on Hades GND.
  Four board hashes identical; the old sparse index is the independent
  reference in the self-check.

**C3. Cache `cells_of_item`.**
- Evidence: the same item's cells are regenerated for targets, sources, zones,
  trace-back and prune; the scan is bbox-area based.
- Method: per-item cell cache invalidated on rip/add, or a raster scanline span
  generator shared with `mark_item`.
- Expected: 0.2-0.5 s on GND/bare.
- Acceptance: identical cell sets on fixtures; SHA-256 identical.
- Files: `router.cpp`, `raster.cpp`.
- Status: **done 2026-11-20, accepted.**  `ItemIndex` owns a per-item cell
  vector, cleared on full `build`, extended by `append`, guarded by the grid
  signature; 12 serial call sites use it, precompute workers keep the direct
  scan (single-thread contract documented).  Test compares every cached list
  byte-for-byte/in order to `cells_of_item` across tracks/pads/vias/rotated
  pads, append and rebuild.  Dev Hades GND **-12.34%** wall (0.94 s of
  `cells_of_item` removed); all four phases improve.  Exact on both boards.

**C4. Mid-pass incumbent needs open count only.**
- Evidence: `score_board()` runs a full `geom::violations` sweep after every
  improving commit; `Score::operator<` compares open first.
- Method: update only `best_score.open` mid-pass; score the best snapshot once
  at the pass boundary.  Keep the same incumbent selection.
- Expected: 0.1-0.5 s on commit-heavy phases.
- Acceptance: same final board SHA-256 on both boards; unit test for the
  incumbent.
- Files: `router.cpp`.
- Status: **done 2026-11-20, accepted.**  `score_items(items, clearance)` is
  everything except open; the mid-pass incumbent records only
  `best_score.open` (from `open_total()`, not `now_open`) and `best_items`,
  setting `best_scored=false`.  `incumbent_beats` materialises the deferred
  part from `best_items` only when open ties.  Probe: 48/24/154/92 mid-pass
  records per phase -> 2/1/2/1 materialisations; 38-41 ms of Hades violations
  sweeps removed per phase.  New `test_incumbent_score_order` pins the split
  and comparator.  Four board hashes identical; part of the Batch 2 package
  (every phase improves).

**C5. Rebuild only the affected band after a rip.**
- Evidence: every rip calls a full `build()`/`make_pristine` over `L*N`.
- Method: reset/re-rasterize only the rows touched by the removed items (plus
  their growth), then re-apply the static pad guards.  Requires a proof that
  the band covers every changed cell.
- Expected: 0.2-0.8 s on rip-heavy GND.
- Acceptance: grid planes byte-identical to a full rebuild after each rip;
  SHA-256 identical.
- Files: `raster.cpp`, `router.cpp`.
- Status: **rejected 2026-11-20: exact and proven, no win.**  The band rebuild
  was implemented with support-reach rows plus dirty rows from direct plane
  writes; a test replayed 8 sequential rips on rectangle and concave outlines
  and compared all five planes byte-for-byte to a full rebuild (300 checks).
  Measured: Hades signals 0 rebuilds, Hades GND 5 calls / 459 rows / 11.5 ms,
  about 20 ms saved (0.3%).  The dirty-row invariant is a permanent
  correctness surface for ~0.02 s, so it was reverted.

**C6. Cache static pad/hole via guards.**
- Evidence: every `build` repaints the same pads/holes into `via_ok_fixed` and
  `pad_near`.
- Method: a base guard plane from immutable pads/holes, copied per build; new
  copper only adds its own guards.
- Expected: 20-50 ms per build; more on rip-heavy runs.
- Acceptance: planes identical to the current build.
- Files: `raster.cpp`.
- Status: **done 2026-11-20, accepted.**  `Grid` keeps a pad-only base copy of
  `via_ok_fixed`/`pad_near` plus a pad-geometry hash; per build it copies the
  base and paints only non-pad items (rippable pre-existing via holes are
  repainted each build).  `test_guard_base` compares the planes byte-for-byte
  to the old full paint on fresh/append/rip cases.  Guard-paint probe: Hades
  signals 26.6 -> 9.55 ms, GND 81.9 -> 13.66 ms (~85 ms removed); dev all four
  phases improve; peak RSS +5.8 MB on Hades GND.

**C7. Cache `open_of` pad flags.**
- Evidence: `cluster_has_pad` rescans clusters on every `open_of`.
- Method: store `has_pad` on `Cluster` when it is built.
- Expected: small; code clarity.
- Acceptance: exact open counts.
- Files: `router.cpp`.
- Status: **done 2026-11-20, accepted as cleanup, not credited.**  Flags are
  rebuilt in `refresh_clusters`; `open_of` reads them with a size-checked
  fallback.  Four board hashes and open counts identical; the effect is below
  the measurement floor (a few hundred calls, a handful of items each).

**C8. Reuse `geom::violations` scratch vectors.**
- Evidence: each score allocates boxes/order/bad vectors and sorts all items.
- Method: reusable buffers; sort order cached while items are append-only.
- Expected: 10-30% of score time.
- Acceptance: exact violation set.
- Files: `geom.cpp`, `router.cpp`.
- Status: **done 2026-11-20, accepted, microbenchmark only.**  `thread_local`
  boxes/order in `geom::violations` and one reusable `score_bad` vector in
  `score_board`; sort order is not cached across calls.  Isolated microbenchmark:
  -1% per call on STM32 (2.38 -> 2.35 us), -3% on Hades (9.8 -> 9.5 us); the
  sweep/bbox work dominates.  Exact; no wall credit.

### D. Structural methods (quality-gated) — **excluded from the current campaign**

The owner's red line is "never sacrifice quality for speed".  These four
methods change the search schedule, tie-break/path selection or GPU dispatch,
so they can produce a different board even when opens/DRC happen to be equal on
the two benchmark boards.  They are **not** part of the exact-only "try all"
pass and must not be attempted without explicit owner approval and a strict
quality gate.  They remain documented for a future, separately approved
experiment.

**D1. One plane field per pass for GND.**
- Evidence: GND is one net; 111 fields are independent pad-to-plane searches.
- Method: compute one field from the plane/largest target set per pass, trace
  every open pad, commit the best paths, recompute after a bounded number of
  commits or at the next pass.  Exact check gates stale paths.
- Expected: GND field 3-10x less; biggest algorithmic win.
- Quality: gated; opens/DRC must not regress.
- Acceptance: Hades GND opens <= baseline, DRC errors <=, log A/B.
- Files: `router.cpp`, `field_cpu.cpp`.
- Status: **blocked by the quality red line; not attempted.**  Changes the
  commit order and can use stale fields; even an exact commit check can change
  the final board.

**D2. A*/bidirectional search for long fields.**
- Evidence: Dijkstra explores the ball of radius `best_src`; long paths (bare/
  GND) dominate.
- Method: multi-target A* with an octile bbox heuristic, or bidirectional
  Dijkstra; same shortest distance, different tie-break/path.
- Expected: 2-5x fewer expansions on long paths.
- Quality: gated; same-cost path, A/B opens/DRC.
- Acceptance: Hades/STM32 opens/DRC not worse; path cost <= baseline.
- Files: `field_cpu.cpp`, `router.cpp`.
- Status: **rejected by the owner (quality red line); do not attempt.**  It
  changes tie-break/path selection; "same cost" is not "same board".

**D3. All-source precompute/pipeline.**
- Evidence: batch 7 only precomputes the first source cluster per net; Hades
  signals has 121 inline fields; GND has one net and no batch parallelism.
- Method: precompute fields for all source clusters of a net against one grid
  snapshot, consume serially; or pipeline the next batch while committing.
  Stale fields are rejected by the exact check.
- Expected: better core use on multi-net boards; GND still needs D1.
- Quality: gated; schedule changes.
- Acceptance: same or fewer opens, DRC not worse, log A/B.
- Files: `router.cpp`.
- Status: **blocked by the quality red line; not attempted.**

**D4. GPU for large exhausted fields only.**
- Evidence: after P0, CPU wins short fields; GPU is opt-in and its window path
  is now fixed in E0.
- Method: dispatch to GPU only when a CPU search has already explored a large
  region without a source, or when the window is huge; keep the soundness check.
- Expected: helps plateau boards; tie-break changes.
- Quality: gated; only after E0 passes.
- Acceptance: E0 green; Hades/STM32 opens/DRC not worse.
- Files: `field_cpu.cpp`, `field_gpu.cpp`, `router.cpp`.
- Status: **blocked by the quality red line; not attempted.**  Dispatch changes
  can change the tie-break and the board.

### E. Engineering

**E0. GPU window parity (P0 correctness).**
- Symptom: `test_field_gpu` test 3 (200x120, window 20..121 x 10..91) fails in
  a no-LTO local build with 3134 mismatches (e.g. L0 (60,10) GPU 408 vs CPU
  400); the GCC PGO training with `--gpu` printed self-check rejections and fell
  back to CPU.  The standard LTO test currently passes, so the failure is
  configuration-sensitive; that is not acceptable for a supported backend.
- Method: root-cause the window boundary/via-edge handling in
  `field_gpu.cpp`/the kernel; compare every cell against the CPU for windows at
  all four edges/corners, 1-cell windows, 2-8 layers, with/without vias,
  `allow_rip`, `via_ok_fixed`; remove silent fallback.
- Acceptance: CPU/GPU equal on every cell for the full matrix; `field_is_sound`
  zero rejections on STM32/Hades; deterministic; test green under Clang LTO and
  a Clang diagnostic build.
- Files: `src/field_gpu.cpp`, `include/openpda/field_gpu.hpp`,
  `tests/test_field_gpu.cpp`, kernel source/cubin.
- Status: **done 2026-11-19 (P0 closed)**.  Root cause was not the kernel: the
  upload cache was keyed on `(Grid address, Grid::version)`, and a fresh stack
  `Grid` can reuse the address with `version == 0`, so a windowed call computed
  on the previous board's occupancy planes.  The cache now memcmps the staged
  image against `occ/fixed/via_ok/via_ok_fixed/hist`; `(address, version)` is
  only a hint.  Also fixed: zero-size rectangles are legitimate one-cell
  windows (no widening), off-board rectangles are clamped like the CPU, and the
  seed filter uses the derived cell window.  Unsupported specs are refused
  explicitly.  `test_field_gpu` covers 306 window/layer/via/rip/delta cases plus
  cost edges, 1x1 seeds, and blob/NVRTC/PTX; green in both Clang profiles.
  STM32 `--gpu --gpu-min-area 100000`: 97 GPU fields, 0 rejections, CPU P0
  hashes exact.  Hades: GPU == CPU on signals/GND, 0 rejections.  Residual risk:
  the kernel's `FG_LIM` distance cap needs >=429 maximum-penalty moves to
  reach; `field_is_sound` rejects and recomputes on the CPU, so it cannot
  corrupt a board.

**E1. Instrumentation and honest reporting.**
- Evidence: `field_seconds` misses discarded `precompute` fields; the cycles
  branch adds `fields`/`field_relaxations` but **not** `field_seconds`
  (`router.cpp:5053-5060`); stage times are not reported.
- Method: add `precompute`, `field`, `wasted_field`, `traceback`, `exact`,
  `mark`, `cluster`, `score`, `build`, `prune`, `stitch`, `cycle` timers; fix
  the cycle sum; add `--profile` or always-on JSON fields.
- Acceptance: counters add up to wall; log entries use them.
- Files: `router.hpp`, `router.cpp`, `main.cpp`.
- Status: **done 2026-11-19**.  `field_seconds` now counts every field
  (consumed + discarded, CPU/GPU backend, nested cycles); `wasted_fields` /
  `wasted_field_seconds` expose the discarded subset; `precompute_seconds`
  and `stages{build,passes,precompute,stitch,plan,pack,window_repair,lns,prune,
  cycles,unaccounted}` are in the JSON report.  `fields` keeps its consumed
  meaning.  Exact on STM32 and Hades; old `field_seconds` numbers are not
  comparable.  Traceback/exact/mark/cluster/score sub-timers are not split
  (they sit inside `passes`/`unaccounted`); add them only when a measurement
  needs them.

**E2. Enforce the memory budget / ring the batch.**
- Evidence: `workers` is capped by 256 MB, but `precompute` allocates
  `batch.size()` full `dist` buffers; s17 peak 447 MB with batch 28.
- Method: a ring of `workers` buffers with on-demand wait, or cap batch by
  memory (the latter changes the schedule; A/B).
- Acceptance: peak RSS <= budget on Hades/STM32; SHA-256 identical if the ring
  preserves the schedule.
- Files: `router.cpp`.
- Status: **not applicable on the two benchmarks.**  Peak RSS measured with
  `measure_peak.ps1` (100 ms `PeakWorkingSet64` samples, router process only):
  STM32 signals 123.7 MB, STM32 GND 28.5 MB, Hades signals 164.6 MB, Hades GND
  106.0 MB, against the 256 MB budget (max 64% used, 91 MB margin).  No code
  change.  `--batch 28` on Hades signals peaks at 493 MB, but the 256 MB cap
  bounds workers, not the `batch.size()` result planes kept for the serial
  consumer; a ring small enough to matter would have to block workers until
  consumption, which changes the schedule (gated, out of this campaign).

**E3. Persistent thread pool.**
- Evidence: `build()` and `precompute()` create/join threads per call/batch.
- Method: a reusable pool sized by `--threads`, with the same work-stealing
  counters.
- Expected: ms-level; less scheduler noise.
- Acceptance: same board; no data races under TSAN or repeated runs.
- Files: `raster.cpp`, `router.cpp`.
- Status: **rejected 2026-11-20, reverted.**  Implemented a `WorkerPool` with
  the same work-claim counters and partition; exact on all four boards.  The
  removable work is 1,851 create+join helpers = ~34 ms over all four phases
  (0.28% of wall); dev paired A/B net -0.29% with per-phase +/-2.6%, below the
  A/A noise.  Adds a process-wide pool lifetime (shutdown/limit/nesting) and
  +4.2 MB RSS; not worth it.  Reverted; tree rebuilds the delivery
  byte-for-byte.

**E4. PGO retrain and cold-stage outlining.**
- Evidence: PGO training uses the temporary STM32 board, 17-open and a region
  run, not the two pinned benchmark boards; A1 measured PGO alone at ~7-10% on
  STM32/Hades, so the profile matters.  `route()` is a 4800-line function with
  plan/pack/LNS/window/prune/cycles in the hot translation unit; `/O3`
  regressed 3.7x.
- Method: train on the pinned STM32 signals/GND and Hades signals/GND (one pass
  each); move cold stages to `noinline` functions; try `/O2` with
  inline-threshold experiments.  Do not blanket-retry `/O3`.  Retraining is
  exact and low risk; outlining needs an A/B.
- Acceptance: SHA-256 identical; wall improved on both boards.
- Files: `build/build_llvm.ps1`, `router.cpp`.
- Status: **done 2026-11-20 (retrain); outlining rejected.**  Training uses the
  pinned STM32/Hades boards with generous budgets and `--threads 1`;
  `-Profile` rebuilds from a frozen profile and `/Brepro` makes the link
  reproducible.  Two `-SkipPgo` builds are byte-identical; two frozen-profile
  PGO builds are byte-identical; two independent trainings still differ, so
  the profile is frozen and recorded.  Outlining: the four never-executed
  stages (plan/pack/window/LNS, 923 lines) were moved into immediately-invoked
  `noinline, cold` closures.  Exact on all four boards (only `plan.seconds`
  differs at 1e-7 s), but the isolated retrained A/B gives STM32 signals
  +1.66% against a -1.59% Hades GND; the "both boards improve" gate fails, so
  it was reverted.  A real extraction into named functions with explicit
  parameter lists (the blocks capture ~20 locals/lambdas) was not attempted;
  that is the large refactor the item excludes.

**E5. Clang-only build/test consistency.**
- Evidence: CMake tests use GCC `-O3`; the delivered binary is Clang `/O2`; a
  no-LTO test build exposed the GPU window issue.
- Method: make Clang+LTO the default test build; keep a Clang diagnostic build;
  remove GCC from active scripts/docs (do not delete historical files yet).
- Acceptance: `test_field_gpu`, router tests, pytest green under Clang.
- Files: `build/build_tests_llvm.ps1`, docs.
- Status: **done 2026-11-19; GCC/CMake tooling removed 2026-11-20.**
  `build/build_tests_llvm.ps1` builds every native test with clang-cl
  (LTO by default, `-SkipLto` for the diagnostic profile, `-Only <name>`,
  `-OutDir`).  The retired CMake project and the GCC build/PGO scripts were
  deleted in the router cleanup; `CXX26.md` and the GCC bug write-up are gone
  with them (the Clang build is the only supported path).  `pytest` stays
  Python-only by design; the native suite is the explicit command above and is
  run in both profiles for every delivery.

**E6. Performance regression harness.**
- Evidence: benchmarks are manual and results are scattered.
- Method: a script that runs STM32 signals/GND and Hades full, records wall,
  opens, DRC, SHA-256, build hash and appends to the tuning log; fail on
  regression thresholds.
- Acceptance: one command reproduces a log entry.
- Files: `bench/`, `PERF_TUNING_LOG.md`.
- Status: **implemented** as `bench/perf_bench.py`.  It records the
  router SHA-256, a source hash and git state; runs STM32 signals/GND and DRC;
  runs `hades_route.py` and parses its signals/GND/DRC lines; writes
  `<out-dir>/perf.json`; prints a log entry; `--append-log` appends it.  It
  never overwrites the log without that flag.  Validated on STM32 against the
  P0 hashes; Hades validation is pending the E1/lane builds.
  Example:
  `python bench/perf_bench.py --out-dir %TEMP%\\opencode\\perf --tag e1
  --append-log`.

**E7. Floating-point geometry audit.**
- Evidence: GCC vs Clang bare results differ (31 vs 28 opens, each stable with
  its own build); `geom::bbox`/raster use `hypot/ceil`.  GCC is retired, but
  Clang release/debug/PGO must be reproducible.
- Method: replace `double` bbox/scan conversion with integer/rational where it
  can change a cell; add cross-build hash checks.
- Expected: reproducibility, not speed; may remove a class of “build changed
  the board” surprises.
- Acceptance: Clang PGO vs non-PGO SHA-256 identical on STM32/Hades.
- Files: `geom.cpp`, `raster.cpp`.
- Status: **done 2026-11-20 for the reproducibility goal.**  Every accepted
  change (E1, A1, C1, B1, B2) produced identical STM32/Hades board SHA-256
  under PGO+LTO and `-SkipPgo`; the retired GCC-vs-Clang difference is not a
  current gate.  Binary reproducibility is handled by `/Brepro` and the frozen
  profile (two builds byte-identical), recorded in `ARTIFACTS.md`.  A full
  integer/rational rewrite of `bbox`/scan conversion was not needed; revisit it
  only if a future Clang version or platform changes a cell.

**E8. Docs cleanup.**
- Evidence: `CLI.md` says prune costs ~18 s (measured ~0.4 s on s17); old GCC
  numbers and s17/bare benchmarks are mixed with current policy.
- Method: mark historical sections, update the benchmark commands, link this
  backlog and the log.
- Files: `CLI.md`, `STATE.md`, `RESULTS_SESSION.md`.
- Status: **done 2026-11-20.**  GCC/MinGW docs carry historical banners;
  s17/bare/17-open and 4-layer numbers are marked historical; the prune note
  says it has not been re-measured on the benchmark boards; `CLI.md` documents
  the current report fields, GPU environment knobs, the two build tiers and
  the frozen-profile rebuild; `STATE.md` and `ARTIFACTS.md` carry the current
  delivery.  If prune cost matters later, measure it on STM32/Hades rather
  than reviving the old 18 s figure.

**E9. Artifact manifest.**
- Evidence: `build/` contains many similarly named binaries.
- Method: a `SHA256SUMS`/manifest that names the delivered binary, source hash,
  build command and date.
- Files: `build/`, delivery docs.
- Status: **done 2026-11-19** as `ARTIFACTS.md`.  It names the delivery,
  its SHA-256 and source hash, the retained controls, the benchmark fixture
  hashes, and the rebuild/check commands.  Update it with every delivery
  rebuild.

**E10. Separate router wall from pipeline wall.**
- Evidence: after P0, Hades signals 8.9 s + GND 6.4 s = 15.3 s router, while the
  full bench still spends time in strip/refill/two DRC calls/close round.
- Method: record router-only and full-bench times separately in every log entry;
  do not optimize the router against a DRC-dominated total.
- Acceptance: every Hades entry states both numbers.
- Files: `bench/hades_route.py`, `PERF_TUNING_LOG.md`.
- Status: **done 2026-11-20.**  `bench/perf_bench.py` records router-only
  signals/GND wall from the reports and the full-bench wall separately, and the
  log entries state both.  The Hades full-bench wall is explicitly marked as
  refill/load-dependent and never used as an A/B; the stable control command is
  `--close-rounds 0 --no-refill`.

## 3. Parallel workstreams (subagents)

- **Lane 0 (P0, independent)**: E0 GPU window parity.  Files: `field_gpu.cpp`,
  `field_gpu.hpp`, kernel source/cubin, `test_field_gpu.cpp`.
  **Done 2026-11-19; E0 closed.**
- **Lane 1 (first)**: E1 instrumentation.  Files: `router.hpp`, `router.cpp`,
  `main.cpp`.  Must land before A/B measurements.
  **Done 2026-11-19; accepted exact.**
- **Lane 2**: A1-A8 and B1-B6 exact field work.  Files: `field_cpu.cpp`,
  `field.hpp`, `router.cpp` (coordinate with Lane 3).
  **Active: A1 in `field_cpu.cpp` (Lane 2A), no `router.cpp` edits.**
- **Lane 3**: C1-C8 non-field exact work.  Files: `router.cpp`, `raster.cpp`,
  `geom.cpp`.
  **Active: C1 in `router.cpp` (Lane 3C), no `field_cpu` edits.**
- **Lane 4**: E2-E4 memory/thread/PGO/outline.  Files: `router.cpp`,
  `raster.cpp`, `build_llvm.ps1`.
- **Lane 5**: D1-D4 quality-gated structural work.  Starts only after exact
  field work and the log harness; each change is an explicit A/B.
- **Lane 6**: E5-E9 build/test/docs/artifact work.

Shared-file rule: only one lane edits `router.cpp` at a time; split by function
region or serialize.  Lanes report their A/B and hashes; the parent reviews and
writes the log entry, so the log has one writer.

Build hazard: a native build compiles the whole tree, so one lane's in-flight
edit can invalidate every binary another lane builds at that moment.  Record the
build time and source hash; never accept an artifact built while another lane is
mid-edit.  If two compiled-file lanes must run together, either serialize their
edits or build from a snapshot; a transient x/y transposition in a shared
`field_cpu.cpp` produced a 13-minute window of wrong boards on 2026-11-19.

## 4. Do not do

- GCC builds, GCC PGO, GCC-vs-Clang comparisons, GCC bug work.
- s17/bare/17-open as performance benchmarks.
- Blanket `/O3` (measured 30.4-30.9 s on s17 vs 8.25 s; bare 163 s vs 44 s).
- Finer grid (0.67x/0.5x both negative).
- More threads on GND (single net, 1.01x measured).
- History decay, per-pass reorder, partition ordering, window rip-up, LNS, pack,
  planner as speed levers (all flat/negative in prior rounds).
- Restoring the clearance-rejection wall (bare lost 19 connections).
- Non-router AVX2 (no gain, GCC stack risk).

## 5. Acceptance gates

- **Exact**: SHA-256 identical on STM32 and Hades; opens identical; DRC classes
  identical or strictly fewer; all tests green; log entry says `exact`.
- **Gated**: opens <= baseline; DRC errors <= baseline; router-created
  violations <= baseline; no new violation class; A/B in the log; deterministic.
- **GPU E0**: full/window cell parity for 2-8 layers and all edge cases; zero
  self-check rejections on STM32/Hades; test green under Clang LTO and a Clang
  diagnostic build.
- A change that cannot meet a gate is reverted, not documented as a win.
