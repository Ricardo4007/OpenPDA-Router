# Performance tuning log

Updated: 2026-11-19.  Companion backlog: `PERF_BACKLOG.md`.

This log is append-only.  Every performance change (accepted or rejected) gets
one entry.  Measurements use only the two benchmark boards:

- **STM32**: `cmiv-stm32f103c8`, pinned bare board
  `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`
  (SHA-256 `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E`),
  then GND on the signals output.  Fixture notes: `tests/stm32/README.md`.
- **Hades**: `tests/hades/HadesMicro/HadesMicro.kicad_pcb`
  (SHA-256 `7265FC8B3A9F1D244AAEB9A458F27F0B586F7F758EF02F9084EEC0352CC5D26C`)
  through `bench/hades_route.py`.

s17, bare 4-layer and 17-open are retired from performance decisions; any
numbers for them in older documents are historical only.

Build policy: Clang 23.1.5 `clang-cl /O2 /arch/AVX2 /MT -flto` + PGO.  GCC builds
and comparisons are retired.  Use two tiers and never mix them:

- **dev screening**: `build_llvm.ps1 -SkipPgo` on both sides.  Fast (~2 min),
  `/Brepro`-reproducible, minimal layout noise; use it to screen algorithmic and
  structural changes.
- **delivery gate**: frozen-profile PGO+LTO on both sides; every final claim and
  every "accepted" entry uses this tier.

A mixed A/B (`-SkipPgo` vs PGO) is invalid: A1 measured PGO alone at ~7-10% on
these boards, so it hides or invents a win.  Layout/inlining work (E4 outlining)
must be judged in the delivery tier.  Record the profile SHA-256 with the binary
SHA-256 (see `ARTIFACTS.md`).

## Entry template

```
### YYYY-MM-DD - <backlog ID> - <short title>

- Build / SHA-256:
- Source state:
- Board / phase:
- Command:
- Rules:
- Wall clock:
- Opens before -> after:
- DRC: unconnected / errors / violations (class notes):
- Board SHA-256:
- Quality class: exact | gated
- Verdict: accepted | rejected | informational
- Notes:
```

Since E1 (2026-11-19), `field_seconds` is the total field compute time
(consumed + discarded, summed over workers, nested cycles included);
`wasted_field_seconds` is the discarded subset.  Old `field_seconds` numbers
measured consumed precomputed fields only and are not comparable.  Use
`seconds` for wall comparisons.

## 2026-11-19 - policy baseline - pre-P0 delivered Clang PGO

- Build: `build/openpda-route-pre-p0.exe`
  SHA-256 `EFDEB174DE1505EC314C09FD42E4B40CBDAE7C15FED2DD16A9D2A2CB25B2B6CA`.
- Source state: delivered source before the P0 early-stop change.
- STM32 signals: 48 -> 0 opens, 1.09 s.
- STM32 GND: 26 -> 1 open, 1.16 s.
- Hades signals: 160 -> 6 opens, 20.2 s.
- Hades GND: 99 -> 1 open, 25.6 s.
- Hades DRC: two pre-P0 runs measured 7 unconnected / 238 violations and
  8 / 305; the refill is not byte-stable.  The 8/305 run had 33 via + 25 track
  dangling items.
- Historical s17/bare/17-open numbers are intentionally omitted; they are no
  longer benchmark boards.
- Verdict: informational baseline.

## 2026-11-19 - P0 - field early stop at the first source

- Build: `build/openpda-route.exe`
  SHA-256 `2915456AAA1C9C56DBFC6A8E5D97C2CD71EF1C57DECD8644D6B2AFF5DBA90D3E`.
- Source state: `FieldSpec::sources` set by every production `compute_field`
  call; CPU Dijkstra stops when the heap cannot beat the closest source cell.
- STM32 signals: 48 -> 0 opens, 0.55 s (was 1.09).
- STM32 GND: 26 -> 1 open, 1.04 s (was 1.16).
- Hades signals: 160 -> 6 opens, 8.9 s (was 20.2).
- Hades GND: 99 -> 1 open, 6.4 s (was 25.6).
- Hades full bench DRC: 7 unconnected / 250 violations; previous same-input
  run was 8 / 305 with more dangling copper.  The 7 / 238 run is a different
  refill.
- Board SHA-256:
  - STM32 signals output `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9`.
  - STM32 GND output `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3`.
  - Hades signals (cycles=1 control input) `EA46D60F4E6DA34BBB2CFE238D16B2183235EABCC1033F9D51D3AA28CD8E475D`.
  - Hades GND (same control input) `41B2B0EA17B041A0392C8E4C864E25A71EE68E7E2A2B87C1E0856959C6B755C4`.
- Exactness: the early-stop and full-field binaries produced identical SHA-256
  boards on STM32 signals/GND and Hades signals/GND (and on the historical
  s17/bare/17-open smoke boards).  Relaxations: STM32 signals 37.6M -> 15.6M;
  STM32 GND 47.8M -> 21.4M; Hades signals 331.6M -> 113.2M; Hades GND
  346.4M -> 78.8M.
- STM32 DRC note (2026-11-19, measured by `bench/perf_bench.py` on the
  pinned fixture): the **two-phase** signals+GND run leaves 4 unconnected /
  31 violations (2 hole_clearance errors, 28 lib_footprint_mismatch warnings,
  1 track_dangling), while the router report says GND 26 -> 1 open.  The 0/31
  figure in `RESULTS_SESSION.md` is the **four-step** `drive_loop.py` chain
  (signals, gnd, targeted `+3.3V,+3.3VA,/HSE_IN`, signals), not this two-phase
  benchmark.  Both numbers are correct for their own command; do not mix them.
- Quality class: exact.
- Verdict: accepted.

## 2026-11-19 - quality decision - clearance-rejection wall

- This is not a performance entry; it constrains every future search change.
- A/B on the same source: keep the pass-scoped hard wall (current), restore it
  at the end of the net, or disable it.
- Results before the policy change: zoneless four-layer 91 / 110 / 117
  unconnected after refill+DRC (violations 184 / 184 / 182); Hades signals
  6 / 5 / 7 opens; s17 29 / 29 / 29; STM32 0/1 for all three.
- Decision: **keep the hard wall**.  Restoring it loses 19 connections on the
  hard board for a one-connection gain on Hades.  Region rejections still
  restore because those paths are geometrically legal.  Code unchanged;
  comments and `BUG_AUDIT.md` #10 corrected.
- Quality class: exact (decision only).
- Verdict: accepted decision.

## 2026-11-19 - queue (planned, not measured)

- E0 GPU window parity: P0 correctness; first independent lane.
- E1 instrumentation: must land before the next A/B entries.
- A1 magic division, A2 via guard planes, A4 window-local dist, A6/A7 buffers.
- B1 proven/ripped precompute skip, B2 sealed-window termination.
- C1 clusters_of spatial index, C4 open-only incumbent.
- D1 GND one-plane-field variant (gated), D2 A*/bidirectional (gated).
- Expected entry order: E1 -> A1/B1/C1 -> A2/A4/A6/A7 -> B2/C4 -> E0 -> D1.

## 2026-11-19 - bench fixture - pin the STM32 inputs

- Not a performance change; this records the benchmark provenance.
- Copied from `%TEMP%\opencode\stm\` into `tests/stm32/`:
  - `cmiv-stm32f103c8-bare.kicad_pcb` from `b_bare.kicad_pcb`,
    SHA-256 `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E`.
  - `cmiv-stm32f103c8.kicad_pcb` from `orig.kicad_pcb`,
    SHA-256 `DF7ECE4E0B633ED6FECAFBC9C35E1AD7482B6991E0D53C88D8E6773254DB20B7`.
  - `cmiv-stm32f103c8-routed.kicad_pcb` from `b_routed.kicad_pcb`,
    SHA-256 `0860106BBF5D83F9C9C63CFB74EE279C735E6060021BAFE1E391A081D46DC901`.
- Verified byte-identical to the temporary originals; outline 49.05 x 34.05 mm.
- Re-ran `kicad-cli 10.0.8 pcb drc --format json` on the pinned bare board:
  65 unconnected / 31 violations by class (1 copper_edge_clearance,
  2 hole_clearance, 28 lib_footprint_mismatch warnings).  This matches the
  recorded baseline; the `lib_footprint_mismatch` warnings are environment
  artifacts and are reported separately.
- Quality class: exact (provenance only).
- Verdict: accepted fixture.

## 2026-11-19 - E1 - instrumentation and honest reporting

- Build: `build/openpda-route-e1-pgo.exe`
  SHA-256 `7F25CB3E752802ED04A363E361372AE571ADEAB188251EE097B327F470FD7D64`
  (Clang 23.1.5 PGO+LTO; a `-SkipPgo` control was also built and matched).
- Source state: E1 only; `field_gpu.cpp` was unchanged when these binaries were
  linked.  The lane's edits: `router.hpp`, `router.cpp`, `main.cpp`,
  `tests/test_router.cpp`.
- Semantics change: `field_seconds` now counts **every** field computation
  (consumed or discarded, CPU or GPU backend), summed over workers, including
  nested `--cycles` sub-runs.  `wasted_field_seconds` is the discarded subset.
  `fields` still counts consumed escalation levels.  Old `field_seconds`
  numbers are not comparable.
- STM32 signals: 48 -> 0 opens; board
  `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9`.
- STM32 GND: 26 -> 1 open; board
  `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3`.
- Hades signals: 160 -> 6 opens (cycles=0 control run); board
  `1DFAB4B437DB1E140BD47C1016CC43988A9FF88D1537F9EA2C15252448808D04`.
- Hades GND: 98 -> 4 opens (same control run); board
  `60C8BE644FF002A188B0578316677FE8D4DB6894AA7A20C997AF38CF17F0B7A8`.
- Hades control command: `hades_route.py --close-rounds 0 --no-refill` with the
  router defaults.  Do not compare these opens with the full-bench 99 -> 1
  entry, which refills and runs the close round; exactness here is
  baseline-vs-E1 under the identical command.
- Exactness: both hashes are identical for the baseline binary, the E1
  `-SkipPgo` binary and the E1 PGO+LTO binary.  STM32 DRC is unchanged at
  4 unconnected / 31 violations for the two-phase benchmark.
- New report keys: `precompute_seconds`, `precomputed_fields`, `wasted_fields`,
  `wasted_field_seconds`, and `stages{build,passes,precompute,stitch,plan,pack,
  window_repair,lns,prune,cycles,unaccounted}`.  `CLI.md` documents them.
- Sample accounting (E1 PGO):
  - STM32 signals: seconds 0.606, field_seconds 0.720,
    precompute_seconds 0.035, precomputed 20, wasted 0;
    stages partition 0.605 + unaccounted 0.001.
  - Hades signals (`--cycles 2`): seconds 15.649, field_seconds 18.092,
    precompute_seconds 5.012, precomputed 160, wasted 62 (4.346 s);
    stages partition 15.587 + unaccounted 0.062.
- Tests: `test_router` green under the Clang diagnostic profile, including the
  new `test_stage_accounting` and `test_cycle_accounting`; `pytest` green;
  CLI-doc check green.  The LTO suite is rerun in the merged gate.
- Quality class: exact.
- Verdict: accepted.

## 2026-11-19 - E1 - old field_seconds is not a speed metric

- The E1 change only fixes accounting; it does not make the router faster or
  slower.  Repeats of one binary varied 14.6-18.7 s on Hades signals, so do not
  read the new totals as a regression.  Use `seconds` for wall comparisons and
  `field_seconds` only to explain where the wall went.

## 2026-11-19 - E0 - GPU window parity (P0 closed)

- Build: `build/openpda-route-gpu.exe`
  SHA-256 `D60C7A25C5BC50509567B18BFEB92ECE29B6A3705902597FAE413EE507C9D68A`
  (Clang -SkipPgo; the delivered PGO binary is rebuilt after the lane merge).
- Root cause (not the kernel): the occupancy-plane upload cache was keyed on
  `(address of the Grid object, Grid::version)`.  `Grid::version` starts at 0
  and a stack `Grid` can reuse the previous object's address, so a fresh board
  with the same address/version skipped the upload and the GPU computed on the
  previous board's `occ/fixed/hist` planes.  The LTO vs no-LTO difference was
  stack layout, not a race.
- Fix: `planes_match()` memcmps the staged host image against
  `occ/fixed/via_ok/via_ok_fixed/hist` on every cache hit; the
  `(address, version)` pair is only a hint.  Also fixed: a zero-size rectangle
  (`x1 == x0`) is a legitimate one-cell window (the GPU no longer widens it to
  the whole board), an off-board rectangle is clamped like the CPU, and the
  seed filter uses the derived inclusive cell window instead of the raw nm
  rect.  The GPU now refuses specs it does not implement (`allowed_layers !=
  0xFF`, `--permissive-via`, region `allow`, restricted `layer_dirs`, >8
  layers) instead of silently differing.  The kernel and cubin are unchanged
  (`sync_cubin.py --check`: `string == .cu: True`, hash `0x496F6BA6E7A7EDA9`).
- Test matrix (every cell, never a sample): 306 window/layer/via/rip/delta
  cases (whole board, all edges, four 3x3 corners, 1x1/1xN/Nx1, partly outside
  left/top/right/bottom, fully outside, non-cell-aligned; L=2/4/8; via+rip, no
  via, no rip; delta 1024/7), 10 cost-edge cases, empty/impassable/out-of-window
  seeds, the 200x120 window case, the 1301x901 whole board and a real 400x300
  window on it, a same-address/same-version cache regression, via-site
  exemptions, and blob == NVRTC == PTX.  All green under both Clang profiles;
  the restored old key fails the new regression test as designed.
- STM32 (`--gpu --gpu-min-area 100000`; the default 5M gate is larger than the
  board): 97 GPU fields, **0 rejections, 0 declines**;
  signals `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9`,
  GND `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3`,
  both equal to the CPU P0 reference.  My own repeat: signals 0.46 s,
  GND 0.63 s (GPU), `backend = gpu-delta`.
- Hades (stripped, rules incl. `--no-rip`): 225 GPU fields, 0 rejections,
  0 declines; GPU == CPU on both phases (signals 26 opens,
  `D003A3D1D194A44683FCFD0AC3996C519798FED66442E06EC4741C40958CCF87`;
  GND 55 opens,
  `EEC148740D0DD9409BB2EFF4FD0D1A785A5901F280AB8481830DE83759AFB258`).
  There is no delivered Hades reference hash; GPU == CPU is the claim.
- Cost: the content check is one memcmp per GPU field (~0.45 ms for a 9.4 MB
  plane image vs ~0.42 ms memcpy plus ~0.9 ms PCIe for the upload it avoids).
- Residual risks: the kernel's `FG_LIM` distance cap needs >=429
  maximum-penalty moves to reach; `field_is_sound` would reject and recompute
  on the CPU, so it cannot corrupt a board.  Device-side races are argued from
  the Bellman fixpoint and stress-tested (delta 7/64, 2/4/8 layers, three
  kernel paths, 10 repeats), not proven by a race detector.
- Quality class: exact (field parity; board hashes identical).
- Verdict: accepted; E0 closed.

## 2026-11-19 - C1 - `clusters_of` spatial index (exact, no wall win)

- Build: `build/openpda-route-c1.exe`
  SHA-256 `40732A318203F9747C5332495A15E321C763F5037F9D6ABB3F30858E60DA48FC`
  (Clang -SkipPgo; a same-source control with the old pairwise loop was built
  for the interleaved A/B).
- Change: `clusters_of` queries the existing `ItemIndex` per member and applies
  the unchanged `shares_layer` / `overlaps` / `touches` predicate; union-find is
  over board item indices.  The bucket-interval argument proves the query is a
  superset of every joining pair, and the emit loop still walks `members`
  ascending, so the partition is item-for-item identical.  New
  `test_cluster_index_partition` asserts the exact ordered grouping on a
  14-item fixture (corner/edge joins, 0.15 mm near-miss, net filter, same-bbox
  different layer, determinism).
- Exactness: STM32 signals/GND and Hades signals/GND SHA-256 are identical to
  the E1 baseline (all four hashes; see the E1 entry).  Opens are unchanged.
- A/B (interleaved, 4 rounds, medians; both `-SkipPgo -flto`):
  - STM32 GND `--threads 1` report seconds 0.9889 -> 1.0021 (+0.013 s).
  - Hades signals report seconds 8.0988 -> 8.1578 (+0.059 s).
  - Hades GND report seconds 7.0371 -> 7.0735 (+0.036 s).
  These are inside the ~5% run-to-run noise; the first non-interleaved session
  showed 11-20% "wins" that were machine drift from the other lanes' builds.
- Actual cost of the function (instrumented, same source): STM32 signals
  0.84 -> 1.08 ms (510 calls), STM32 GND 1.97 -> 1.84 ms (226), Hades signals
  30.3 -> 27.1 ms (3257), Hades GND 11.8 -> 13.4 ms (1151).  The whole function
  is <=35 ms per run, not 0.2-0.5 s.  Microbenchmark: a 380-item net refresh
  0.50 -> 0.07 ms (7.2x); a whole-board 112-net refresh 0.939 -> 0.523 ms.
- Quality class: exact.
- Verdict: accepted as an exact scalability/cleanup change, **not credited as a
  speed win**.  The backlog's 0.2-0.5 s expectation was wrong; do not quote C1
  as a wall-clock improvement on STM32/Hades.  The partition test and the
  7x large-net microbenchmark are the reason to keep it; reverting the one
  function is safe if the maintenance contract is unwanted.
- Process note: between 22:03 and 22:16 an in-flight A1 `field_cpu.cpp` had
  x/y transposed in its fast-division path, so *any* binary built in that
  window diverged from E1 regardless of C1.  A1 fixed it at 22:16; this C1
  binary is post-fix and exact.  Do not reuse artifacts built in that window.

## 2026-11-19 - A1 - exact fast division in the CPU field pop loop

- Build: `build/openpda-route-a1-pgo.exe`
  SHA-256 `0E5FB88166CAEE4C24E4503C23927B3A560F55F642A9F7591C944A82A73FF51C`
  (Clang 23.1.5 PGO+LTO).  `-SkipPgo` control:
  `build/openpda-route-a1.exe`
  SHA-256 `39A372556988F19D437BD93815A7B61DA5B296EA531AD7F116D5B48C2EC3B159`.
- Change: `src/field_cpu.cpp` only.  `u/N`, `u%N`, `rem/W`, `rem%W`
  in the per-pop loop and the seed loop are replaced by a 32x32->64
  multiply-shift `FastDiv`.  For divisor `d`, `s = floor(log2 d)`,
  `P = ceil(2^(32+s)/d)`, `E = P*d - 2^(32+s)`; the floor is exact when
  `n*E < 2^(32+s)`.  The setup re-checks `max_n*E < Q` with the real numerator
  bound and falls back to `/` if it cannot prove exactness; `d == 0` also
  falls back.  Powers of two use `P = 2^31` and are exact on the full 32-bit
  range.  The domain `n < 2^31` covers `u < L*N` and `rem < N`; `plane` is a
  positive int.  `Grid::idx` and every header are unchanged.  `field_is_sound`
  deliberately keeps plain `/`/`%` so it remains an independent validator.
- Machine-check against the verbatim-extracted helper: 52.7G boundary checks,
  156.5M checks for every divisor in [1, 2^20] at the real board bounds, 67.1M
  dense checks, and 40M random divisor/n checks; 0 failures.
- Exactness: STM32 signals/GND and Hades signals/GND SHA-256 are identical to
  the E1 baseline, with identical relaxations:
  STM32 signals 15,577,607; STM32 GND 21,380,510;
  Hades signals 128,292,163; Hades GND 85,267,879.
- A/B (PGO vs PGO, paired alternating rounds, medians):
  - `--threads 1`: field_seconds STM32 signals 0.514 -> 0.464 (-10.7%),
    STM32 GND 0.907 -> 0.825 (-9.3%), Hades signals 11.20 -> 9.54 (-14.5%),
    Hades GND 5.39 -> 4.94 (-9.4%).  Wall follows (-6.9% to -13.5%).
  - default threads: field_seconds -5.3% to -9.9%, wall -3.8% to -9.0%.
  - My independent STM32 run: signals 0.52 s / GND 0.98 s, both exact.
- Control rule: a `-SkipPgo` build is **not** a fair timing control against the
  PGO baseline; PGO alone is worth ~7-10% here.  Build both sides with the same
  profile for A/B.  (Hash gates may use either profile.)
- Quality class: exact.
- Verdict: accepted.

## 2026-11-19 - delivery - E0+E1+A1+C1 merged PGO+LTO

- Build: `build/openpda-route.exe`
  SHA-256 `0E6F9F716A896025415C6311351183BD36E5C21C9F367DB5F5F2A1E69F1C85E4`
  (Clang 23.1.5 `/O2 /arch:AVX2 /MT -flto` + PGO).  The previous P0 delivery is
  kept as `build/openpda-route-p0.exe`
  (`2915456AAA1C9C56DBFC6A8E5D97C2CD71EF1C57DECD8644D6B2AFF5DBA90D3E`).
- Contents: E0 GPU window parity, E1 instrumentation, A1 fast division,
  C1 cluster spatial index.  Kernel/cubin unchanged.
- Source state: git `26c88d5 +dirty`; router source hash
  `8AC3A4814A60149D7A8FB03771E8F1572A6EA2C6977A1F9056CD8987A1812218`.
- Exactness: STM32 signals/GND and Hades signals/GND SHA-256 are identical to
  the E1 baseline; opens 48->0 / 26->1 and 160->6 / 98->4.  STM32 two-phase
  DRC 4 unconnected / 31 violations (3 copper), unchanged.
- GPU: STM32 `--gpu --gpu-min-area 100000` reproduces the same two CPU hashes
  with `backend=gpu-delta`, 0 self-check rejections; Hades GPU == CPU.
- Timings (idle machine, medians): STM32 signals 0.545 s at `--threads 1`,
  0.523 s at 28 threads; GPU signals 0.388 s / GND 0.536 s.  A1's paired A/B
  remains the speed evidence; this entry only certifies the merged delivery.
- Tests: full Clang suite green under both LTO and the no-LTO diagnostic
  profile (`build/clang-tests-merged-lto`,
  `build/clang-tests-merged-diag`); `pytest` exit 0; CLI-doc check
  77 flags / exit 0.
- Quality class: exact.
- Verdict: current delivery.  Future A/B must use this binary (same profile)
  as the baseline, not the E1 or P0 binary.

## 2026-11-19 - merged-full - official two-board run

- Build: `build/openpda-route.exe`
  SHA-256 `0E6F9F716A896025415C6311351183BD36E5C21C9F367DB5F5F2A1E69F1C85E4`
  (E0+E1+A1+C1, Clang PGO+LTO).  Harness:
  `perf_bench.py --router build/openpda-route.exe --out-dir <tmp> --tag merged-full`.
- STM32 signals: 48 -> 0 opens, **0.58 s** (P0 0.55, E1 0.68); board
  `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9`.
- STM32 GND: 26 -> 1 open, **0.93 s** (P0 1.04, E1 1.29); board
  `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3`.
- STM32 two-phase DRC: 4 unconnected / 31 violations (3 copper; unchanged).
- Hades signals: 160 -> 6 opens, **7.30 s** (P0 8.9; E1 control not directly
  comparable); board
  `4EE936EAD16DFB5BBEFD34908EF8AB2579FE4DCDC4326384BDC19CDA471E444D`.
- Hades GND: 99 -> 1 open, **5.80 s** (P0 6.4); board
  `08626B4766C12DD65D00218679C50FEEFB6418A47E558DB0D37562179FE07E51`.
- Hades full bench: 26.4 s; bench DRC 7 unconnected / 263 violations (the
  refill is not byte-stable; P0 measured 7 / 251).  The stripped/refilled input
  board hash differs between those two runs (P0 `E85C2BA9...`, merged
  `13C5124A...`), so the 12 extra `shorting_items` are refill variation, not a
  code regression.  Same-command controls (E1, A1, C1) are byte-exact.
- The Hades board hashes here come from the full bench (refill + close round),
  so they are not the `--close-rounds 0 --no-refill` control hashes in the E1
  entry; only same-command comparisons are valid.
- Single-run wall clock, machine otherwise idle; the A1 paired A/B remains the
  speed evidence (-3.8% to -13.5% wall).  This entry certifies the delivered
  binary and records the official chain.
- Quality class: exact (same opens and DRC classes as P0 on both boards).
- Verdict: informational, accepted as the current delivery.

## 2026-11-20 - B1 - skip proved/ripped precompute fields

- Builds: `build/openpda-route-b1-pgo.exe`
  SHA-256 `7D61FD06E6DE8C1177199384036ADB88ACB6C39ABE944A36819D996DDDD933B9`
  (PGO+LTO candidate); `build/openpda-route-b1.exe`
  SHA-256 `7F934DC5667F7775F0A7BE27CDC6EB7489896ED8B3C318E1AC50CA2900C86D60`
  (`-SkipPgo` control).
- Change: `src/router.cpp` only.  `prepare_job` is split into
  `prepare_job_source` (cluster order, source cluster, `job.key`) and the
  cell-list body.  The batch worker checks `ripped_nets.contains(net)` and
  `proven.contains(job.key)` before the cell lists, the `dist.assign`, and
  `compute_job_field`.  The key uses the same `cluster_order` / `by_size[0]` /
  `cluster_signature` / `cluster_key` as the consumer's `proven_key`.
  Skipped jobs are not `precomputed_fields`, `field_seconds` or `wasted_*`;
  fields still computed and later discarded are still counted.
- Monotone proof: `proven` and `ripped_nets` are insert-only for the life of the
  phase; the consumer tests both before the precomputed-field lookup, so a
  skipped key could never have been consumed.  `open_of`, cluster count and
  target emptiness are deliberately **not** used because commits can change
  them before the consumer runs.
- Exactness: STM32 signals/GND and Hades signals/GND SHA-256 identical to the
  merged delivery; opens 48->0 / 26->1 and 160->6 / 98->4; `fields` and
  `field_relaxations` identical; STM32 two-phase DRC identical
  (4 unconnected / 31 violations).  Hades control DRC unconnected 11 in both;
  the violation total varies with the refill (see below).
- Waste removed: Hades signals 62/62 precomputed fields (1.751 s field CPU,
  1.161 s precompute wall); STM32 GND 4/4 (0.146 s field CPU, 0.149 s wall).
  STM32 signals and Hades GND had no waste and skip nothing.
- A/B (PGO vs PGO, 4 paired alternating rounds, medians):
  - Hades signals 7.359 -> 6.609 s (-10.2%); STM32 GND 0.896 -> 0.802 s
    (-10.4%); net over the four phases -0.52 s.
  - STM32 signals 0.480 -> 0.522 s and Hades GND 6.618 -> 6.900 s are **not**
    caused by the skip (those phases skip nothing).  The same source built
    three times gave three PGO binaries with STM32 signals field_seconds
    0.553-0.635 s; `/O2 + LTO + PGO` layout is not reproducible with the
    current time-budget-limited training.  This is E4/E7 work, not a B1
    regression.
- Full-bench caution: Hades full-bench wall and DRC differ run-to-run because
  the input is stripped and refilled each time (stripped SHA `13C5124A...` vs
  `1792E617...` in two runs); do not use a single full-bench wall as A/B.
  Same-command controls are byte-exact.
- Tests: `test_router` green under both Clang profiles; `pytest` green.
- Quality class: exact.
- Verdict: accepted.  Delivery is rebuilt after E4 retrains PGO on the pinned
  boards; the B1 candidate itself is not installed.

## 2026-11-20 - E4 - PGO retrain on the pinned boards + frozen profile

- Build: `build/openpda-route.exe`
  SHA-256 `A74ADE9E3C39B7F2877F500125A0F003F3F596844EAC330D2D91F7FB9F328680`
  (Clang 23.1.5 PGO+LTO).  Profile: `build/openpda-e4.profdata`
  SHA-256 `ACEEF94B2F8F9D59F445AA17AFF512CEACD8BFAB0DCA9EB30D4D8EDA5B00C2E5`.
- Build changes (`build/build_llvm.ps1`):
  - training now uses the pinned `tests/stm32/...-bare.kicad_pcb` and a
    stripped `tests/hades/...` board, with the Hades bench rules
    (`--batch 7 --pair-order nearest --cycles 2`), not `%TEMP%` copies;
  - generous time budgets (180 s STM32, 300 s Hades) so a training run is not
    cut short by machine load;
  - `--threads 1` for training, so control flow and profile counters do not
    depend on thread scheduling;
  - `-Profile FILE` rebuilds from a frozen profile;
  - `/Brepro` on the link.
- Reproducibility:
  - two `-SkipPgo` builds of one source are **byte-identical**
    (`48593FB3...`);
  - two PGO builds from the same frozen profile are **byte-identical**
    (`A74ADE9E...`), and the in-run build `e4e` equals the frozen rebuilds;
  - two independent *training* runs still produce different profiles/layouts
    (`e4c` `EB9B2A28...` vs `e4d` `ACC65566...`), so the profile is the only
    non-reproducible input.  Freeze it after training; record its hash.
- Exactness (20 boards across the A/B): STM32 signals/GND and Hades
  signals/GND SHA-256 identical to the merged delivery
  (`A62C1C13...`, `11F39963...`, `1DFAB4B4...`, `60C8BE64...`), opens
  unchanged, `fields`/relaxations unchanged.  The candidate includes B1.
- A/B vs the merged delivery on stable controls (median, 3 paired rounds for
  STM32, 2 for Hades; this compares B1+E4 as a package):
  - STM32 `--threads 1`: signals 0.646 -> 0.685 s (+6.1%, layout noise; B1
    skips nothing on signals), GND 1.180 -> 1.038 s (-12.1%);
    field_seconds +7.0% / -13.2%.
  - STM32 default threads: signals 0.638 -> 0.628 s (-1.7%),
    GND 1.196 -> 1.010 s (-15.5%); field_seconds -1.5% / -17.7%.
  - Hades control (`--close-rounds 0 --no-refill`, `--cycles 2`):
    signals 11.696 -> 11.228 s (-4.0%), GND 11.264 -> 11.036 s (-2.0%);
    field_seconds -10.2% / +1.1%.
  The GND wins are B1's removed waste plus the retrained layout; the signals
  delta is within layout noise.  Net over the phases is positive.
- Delivery: installed as `build/openpda-route.exe`.  The merged
  `0E6F9F71...` binary is kept as a control.
- Tests: full Clang suite green under LTO
  (`build/clang-tests-final-lto`) and the no-LTO diagnostic profile
  (`build/clang-tests-final-diag`); `pytest` exit 0; CLI-doc check exit
  0.
- Quality class: exact.
- Verdict: accepted.  Future delivery rebuilds should use the frozen profile;
  retraining is allowed but must record a new profile and binary SHA.

## 2026-11-20 - final-full - delivery smoke (not A/B)

- Build: `build/openpda-route.exe`
  SHA-256 `A74ADE9E3C39B7F2877F500125A0F003F3F596844EAC330D2D91F7FB9F328680`.
- STM32 signals 0.79 s / GND 1.05 s; both board hashes exact; DRC
  4 unconnected / 31 violations (3 copper), unchanged.
- Hades signals 11.30 s / GND 12.50 s, full bench 41.6 s; opens 160->6 /
  99->1; bench DRC 7 unconnected / 243 violations.
- The full-bench wall is **not** an A/B: the Hades input is stripped and
  refilled each run, and the refill is not byte-stable (stripped SHA and
  `shorting_items` vary).  The stable control medians in the E4 entry are the
  speed evidence.  This entry only certifies the delivered chain runs and
  keeps the same opens/DRC classes.
- Quality class: exact.
- Verdict: informational.

## 2026-11-20 - B2 - certified sealed-window termination

- Builds:
  - delivery: `build/openpda-route-b2.exe`
    SHA-256 `7BCBD2F9074A086D3A53CBE25CE5F8B259ABE6B6641E9A338A20BCA08907B863`
    (B2 source, frozen profile `ACEEF94B...`); a second `-Profile` build
    reproduced this SHA byte-for-byte.
  - dev screening: `openpda-route-b2-dev.exe`
    `BD1AEEC86079BBBEC75E0152A7BA54F5F55CA96153B57303879C162EBD264BF1`;
    matched pre-B2 `-SkipPgo` control `openpda-route-base-dev.exe`
    `48593FB3AC3966A84BEAC8187BC918B6F8C4C5723CC10EE259D6BC4C849E3D3F`.
- Change: `certify_sealed` in `field_cpu.cpp` publishes `FieldStats::sealed`
  from the returned `dist` for both backends.  Criterion: exhausted field, all
  sources inside the window, no passable target outside it, and no reachable
  cell on a non-board (artificial) window edge.  Such a reachable set is the
  entire connected component, so widening cannot add a cell.  Diagonal and via
  edges are covered (a move leaving the window must start on the crossed edge;
  a via never changes x/y).  All three escalation ladders stop after a sealed
  level-0 exhaustion.  New counters `sealed_fields` and
  `widened_fields_skipped`.
- Exactness: STM32 signals/GND and Hades signals/GND SHA-256 identical to the
  delivery; opens unchanged (48->0, 26->1, 160->6, 98->4); STM32 two-phase DRC
  identical (4 unconnected / 31 violations); Hades full-bench DRC has the same
  class histogram.  `relaxations` drop only where ladders were skipped:
  STM32 GND 21,380,510 -> 19,156,654; Hades signals 128,292,163 -> 117,473,996;
  signals/GND with no sealed work unchanged.  GPU `--gpu --gpu-min-area 100000`
  gives the same hashes and the same 0/0 and 2/2 sealed/skipped counters.
- A/B (paired alternating rounds, medians):
  - Dev tier (`-SkipPgo` both sides, 4 rounds): STM32 GND -5.2% wall / -6.1%
    field; Hades signals -9.9% wall / -8.6% field; STM32 signals +0.2%;
    Hades GND +4.0% (zero sealed work, noisy control).
  - Delivery tier (frozen profile both sides, 8 rounds): STM32 GND -5.2% /
    -5.8%; Hades signals -8.4% / -8.5%; STM32 signals +0.1%; Hades GND -0.9%.
  - The two tiers agree on direction and magnitude; this is the first
    validation of the dev-screening / delivery-gate workflow.
- Tests: full native suite green under LTO
  (`build/clang-tests-b2-lto`) and no-LTO diagnostic
  (`build/clang-tests-b2-diag`); new sealed/non-sealed/caged fixtures;
  `pytest` 111 passed / 15 skipped; CLI-doc check exit 0.
- Quality class: exact.
- Verdict: accepted.  Installed as `build/openpda-route.exe`.

## 2026-11-20 - A2 - via guard planes (exact, rejected, reverted)

- Builds: dev `build/openpda-route-a2-dev.exe`
  SHA-256 `ADD608B47EE7B2A8149698407543262E01802BCF19147EFEC7AA2A441B1D2F89`;
  delivery `build/openpda-route-a2.exe`
  SHA-256 `A718D3BAD33F54A0ABA5E13544FBA0502F96DF9657962B6F6B0354B4EF0C7643`
  (frozen profile, reproduced byte-for-byte in a second object dir).
- Change: `Grid` gained `fixed_any[N]` / `conflict_any[N]` guard planes and
  `guard_version`; `raster.cpp` maintains them in `make_grid`, `build`, `mark`,
  `block` via `guard_rect`, and `compute_field_cpu` reads them instead of the
  per-pop `for (l < L)` scan for `any_fixed`/`any_conflict` (the `any_own` scan
  stays).  Stale planes (router poison/restore or history bumps) are rebuilt
  into a local buffer when `guard_version != version`.  Raster tests assert the
  full-plane OR on every mutation path; a forced-stale field test passes.
- Exactness: all four board SHA-256 and `field_relaxations` identical to the
  B2 delivery; opens and DRC unchanged; GPU `--gpu --gpu-min-area 100000` gives
  the same hashes, 0 self-check rejections, same sealed/skipped counters.
- Delivery-tier A/B (frozen profile both sides, 8 paired rounds, medians):
  STM32 signals +9.18% wall / +8.77% field; STM32 GND +9.11% / +8.96%;
  Hades signals +4.74% / +3.75%; Hades GND +2.64% / +0.06%.
- Dev-tier A/B (`-SkipPgo`, 4 rounds): STM32 +3.02% / +2.10%,
  Hades signals -2.08%, Hades GND -0.89%.  A single measurement binary with a
  runtime old/new switch (same function, 6 rounds) shows the real algorithmic
  effect: L=2 loses 0-3%, L=4 gains 2.4-3.8%; net over four phases about
  -0.12 s.  The change cannot survive the profile discard.
- Cause of the regression: editing `compute_field_cpu` makes the frozen PGO
  profile's function hash mismatch, so clang discards up to ~3.9e10 counts for
  that function; it runs on static heuristics and LTO moves the non-field
  `route()` code.  Any A2-like micro-optimization in this function needs a
  fresh retrain before it can be judged, and the expected net is smaller than
  the layout noise.
- Decision: **rejected and reverted**.  Restored `raster.hpp/raster.cpp` from
  the pre-A2 snapshot and `field_cpu.cpp` from the post-B2 snapshot; removed
  the guard tests.  The restored tree rebuilds the B2 dev binary
  (`BD1AEEC8...`) and the B2 delivery (`7BCBD2F9...`) byte-for-byte; the full
  test suite is green (raster back to 120 checks).
- Quality class: exact, but the performance gate failed.
- Verdict: rejected; do not re-apply without a retrain and a delivery-tier win.

## 2026-11-20 - E4-final - retrain on the B2 source (neutral, not installed)

- Build: `build/openpda-route-final-retrain.exe`
  SHA-256 `929C4E6C4E1AF351BF15F4EDA4D460E8C660A251C456733E23E155C4F0AE3FEF`;
  profile `build/openpda-final-retrain.profdata`
  SHA-256 `C0A2E6E4789B1A23AD5E95DA0F808DC37D2F9AB47B9A26AA080BD79F48975A8B`
  (trained on the B2 source, pinned STM32/Hades, `--threads 1`).
- Purpose: the installed B2 binary uses the E4 profile trained on the B1
  source, so `compute_field_cpu`/`route` counts are partly discarded.  A retrain
  on the exact B2 source removes that mismatch.
- Paired A/B vs the installed delivery (`7BCBD2F9...`, 4 STM32 rounds /
  2 Hades rounds, medians): STM32 signals -0.1% wall / +0.9% field, GND -1.8% /
  -1.8%; Hades signals +0.5% / +1.3%, GND -0.1% / +0.1%.  Boards identical in
  every round.
- Decision: **not installed**; the retrain is neutral on the benchmark boards.
  Keep `7BCBD2F9...` as the delivery.  The B2 profile mismatch is measurable
  only as noise here; the A2 case showed that a *small* algorithmic change plus
  a discarded profile can still lose, so future micro-optimizations in
  `compute_field_cpu` need a retrain before judging, not after.
- Quality class: exact.
- Verdict: informational; control retained.

## 2026-11-20 - quality policy - D1-D4 excluded from the campaign

- The owner's red line is "never sacrifice quality for speed".  The D group
  (D1 GND one-plane field, D2 A*/bidirectional, D3 all-source pipeline,
  D4 GPU-for-large-fields) changes the search schedule, tie-break/path
  selection or GPU dispatch.  Even when opens/DRC are equal on the two
  benchmark boards, the produced board can differ, so these are not part of
  the exact-only "try all" pass.
- D2 is explicitly rejected by the owner (A*/bidirectional changes the path
  tie-break).  D1/D3/D4 are blocked for the same reason and need explicit
  approval plus a strict quality gate before any future experiment.
- `PERF_BACKLOG.md` section D and its header now say this.  The active work
  remains the exact items; a gated change is never accepted as a speed win in
  this campaign.

## 2026-11-20 - Batch 1 - A7/A5/B4/C7/C8 accepted, B6 rejected

- Final delivery: `build/openpda-route.exe`
  SHA-256 `F9B5D7EFB2B3DD3BF2712BA30C6FB13D1B8360337E8A7CFBFDC8217A2847920B`;
  profile `build/openpda-b1.profdata`
  SHA-256 `8F5F5614E559577BD9D09E64AA205F87040692B1477636A63123344D5E5AF92F`
  (retrained on the final Batch 1 source, pinned STM32/Hades, `--threads 1`).
  A second `-Profile` build reproduced `F9B5D7EF...` byte-for-byte.
- Measurement caveat: the machine was intermittently loaded (MATLAB etc.;
  idle load 1-29%).  An A/A run showed paired-median spreads of +/-2-6% on
  Hades; absolute Hades GND drifted from 6.5 s to 8.5 s between windows.  The
  decisions below rest on effects that reproduce across tiers plus mechanism,
  never on one noisy number.
- A7 (single dist fill): **accepted**.  `DistPlane` uninitialised owner plus
  `compute_field` as the only writer; five redundant call-site fills removed.
  Exact; dev -0.3% to -2.9% wall, delivery net -0.4% to -2.6%.  Uninitialised
  contract documented; verified by inspection + board hashes, not MSan.
- A5 (source bitset): **accepted**.  Per-worker bitset + bbox prefilter, pointer
  hoisted.  Hades GND -6% to -7% wall / -10% field in the clean window (a
  loaded window showed -14%, not quoted); other phases neutral/slightly
  positive.  Four board hashes and relaxations identical.  **The frozen E4
  profile distorts it (+8-12% on three phases, the A2 effect); only the
  retrained `openpda-b1.profdata` delivery is valid.**
- B4 (zero-pass stop): **accepted**.  Guards `relayer_blocker`,
  `reorder_nets`, `hist_decay`.  The benchmark commands already stop on the
  same pass (0 saved); with `--stagnant 10` it saves 7 passes with the same
  board.  Not a wall win.
- B6 (repair buffer reuse): **rejected/reverted**.  A7 removed the fill; only
  a sub-ms allocator remained, and a persistent buffer raises RSS by one plane.
- C7 (pad-flag cache): **accepted, not credited**.  Flags rebuilt in
  `refresh_clusters`; exact; effect below the floor.
- C8 (`geom::violations` scratch): **accepted, microbenchmark only**.  -1% per
  call on STM32, -3% on Hades; exact; no wall credit.
- Final package A/B vs the previous B2 delivery (4 paired rounds, medians):
  STM32 signals -0.66% wall / +3.15% field; STM32 GND +1.06% / +2.18%;
  Hades signals +0.78% / +5.05%; Hades GND -14.21% / -18.65% (slow-window
  baseline; cleaner A5 runs put it at -6% to -7%).  Net wall about -1.2 s.
  The signals/GND non-GND deltas are within the measurement noise; the Hades
  GND win is the substantive change, plus A7's small memory-bandwidth saving.
- Exactness (delivery): STM32 signals/GND `A62C1C13...` / `11F39963...`,
  opens 48->0 / 26->1, two-phase DRC 4 unconnected / 31 violations; Hades
  signals/GND `1DFAB4B4...` / `60C8BE64...`, opens 160->6 / 98->4.
  `fields`, relaxations, sealed/skipped and wasted counters identical.
- Tests: full Clang suite green under LTO (`clang-tests-batch1-lto`) and the
  no-LTO diagnostic (`clang-tests-batch1-diag`); `pytest` green; CLI-doc check
  green.
- Quality class: exact.
- Verdict: accepted.  Delivery switched to `F9B5D7EF...` with profile
  `8F5F5614...`; do not pair A5 with the old E4 profile.

## 2026-11-20 - Batch 2 - A6 heap pool, A8, C4 accepted; B5 not proven

- Final delivery: `build/openpda-route.exe`
  SHA-256 `74A7C26664A95B3A698667E2C5C710A1009C40EEB2D076C23C904276A040944F`;
  profile `build/openpda-b2.profdata`
  SHA-256 `846D95BB67AA88A75453CF4062CC3FD6C8F51E3C484E872EA609449E8676D602`
  (retrained on the final Batch 2 source).  A second `-Profile` build
  reproduced `74A7C266...` byte-for-byte.
- A6 (heap pool): **accepted (heap half)**.  One `thread_local RadixHeap` per
  worker, `clear()` resets all 33 buckets/size/last.  A negative-control test
  with a partial clear fails four tests, so the reset is guarded.  The
  distance-buffer pool half was **rejected**: exact, but Hades signals peak RSS
  163 -> 267 MB (+63%) with no wall win; reverted.  Heap-only RSS is neutral.
- A8 (seal-certificate coordinates): **accepted, work removed, not credited
  alone.**  The per-target `% N`, `% W`, `/ W` were in `certify_sealed`, which
  runs on every field; it now uses the proven `FastDiv` pair and skips the
  split when the window covers the board (level-2 and all GND/plane fields).
  Seed set/order unchanged; four board hashes identical.  Single-item wall is
  inside the machine noise.
- B5 (cycles inner loop): **rejected, not proven.**  Measured ceiling 0.043 s
  setup per Hades-signals cycle (~0.6%); the rest is real routing.  An inner
  loop would need a provably identical reset of grid/hist/version, zone_grid,
  regions, styles, ItemIndex, clusters/pad flags, fanout, proven,
  rip_count/rip_forbidden, poison, best_items/best_score and the deadline
  rebasing plus the parent/nested gates.  Recursion kept.
- C4 (deferred incumbent): **accepted.**  `score_items` covers everything but
  open; mid-pass records only `best_score.open` (from `open_total()`, not
  `now_open`) and `best_items`, and `incumbent_beats` materialises the deferred
  part from `best_items` only on an open tie.  Probe: 48/24/154/92 mid-pass
  records -> 2/1/2/1 materialisations; 38-41 ms of Hades violations sweeps
  removed per phase.  New `test_incumbent_score_order` pins the split and
  comparator.
- Package A/B vs the Batch 1 delivery `F9B5D7EF...` (6 paired rounds, boards
  identical every round):
  STM32 signals -3.28% wall, STM32 GND -2.86%, Hades signals -3.12%,
  Hades GND -5.27%; net about -0.63 s over the four phases, every phase
  better.  `field_seconds` -2.2% to -6.1% on the GND phases.
- Exactness: four board hashes, opens, `fields`, `field_relaxations`,
  `precomputed_fields`, `wasted_fields`, `sealed_fields`,
  `widened_fields_skipped` identical; STM32 DRC 4/31 identical; Hades control
  11 unconnected with the same class set.
- Tests: full Clang suite green under LTO (`clang-tests-batch2-lto`) and the
  no-LTO diagnostic (`clang-tests-batch2-diag`); `pytest` exit 0; CLI-doc
  check exit 0.
- Quality class: exact.
- Verdict: accepted.  Install the candidate with `openpda-b2.profdata`; do not
  pair it with the older profiles.

## 2026-11-20 - Batch 3 - C3/C6 and C2 append accepted; C2 dense/C5 rejected

- Final delivery: `build/openpda-route.exe`
  SHA-256 `32E88C8C63C488FCF983CFAC28FF115096499D034B479ABC13A5FF26985C6B84`;
  profile `build/openpda-b3.profdata`
  SHA-256 `2ECC0F930F1D71758A6F182F325854E5CA19EFA4AEA8BA2AE11F05E0FF994781`.
  A second `-Profile` build reproduced `32E88C8C...` byte-for-byte.
- C2 (ItemIndex): **dense bucket rejected, append-only path accepted.**  The
  dense rectangle is 4.6-12x faster at index build but slower overall
  (Hades GND +1.3% reproducibly); its footprint/clear costs more than the saved
  hash work.  The append path is kept because C3 needs it: removing append
  costs +6.1% on Hades GND.  The old sparse index is the independent reference
  in `item_index_self_check` (400 random boxes, append, rebuild).
- C3 (cells_of_item cache): **accepted.**  `ItemIndex` owns a per-item cell
  vector, cleared on full build, extended by append, grid-signature guarded;
  12 serial call sites use it; precompute workers keep the direct scan.  Test
  compares every cached list byte-for-byte/in order.  Dev Hades GND -12.34%
  wall (0.94 s of cell scans removed); all four phases improve.
- C5 (band rebuild): **rejected, exact and proven but no win.**  Support-reach
  + dirty rows, 8 sequential rips on rectangle/concave outlines compared all
  five planes byte-for-byte to a full rebuild (300 checks).  Hades GND: 5
  calls / 459 rows / 11.5 ms, ~20 ms saved (0.3%); the permanent dirty-row
  correctness surface is not worth it.  Reverted.
- C6 (pad guard base): **accepted.**  Pad-only base copy + pad-geometry hash;
  per build copy + paint non-pad items.  `test_guard_base` compares planes
  byte-for-byte to the old full paint on fresh/append/rip cases.  Guard-paint
  probe: Hades signals 26.6 -> 9.55 ms, GND 81.9 -> 13.66 ms; all four phases
  improve; peak RSS +5.8 MB (99.3 -> 105.1 MB), far below the A6 rejection.
- Package A/B vs the Batch 2 delivery `74A7C266...` (4 paired rounds, boards
  identical every round): STM32 signals -1.29%, STM32 GND -5.31%, Hades
  signals -2.07%, Hades GND -12.88%; net about -0.90 s over four phases.
- Exactness: four board hashes, opens and all counters identical; STM32 DRC
  4/31 identical; Hades control 11 unconnected with the same class set.
  Hades violation totals are refill-dependent (two DRC runs of one board:
  241 vs 297), so only the class set/unconnected count is a gate.
- Tests: full Clang suite green under LTO and no-LTO diagnostic
  (`clang-tests-b3-final2-{lto,diag}`): geom 81, kicad 97, raster 150,
  field_gpu PASS, select 17, planner 21, router all, region 23; `pytest`
  126 tests, 0 failures, 15 skipped; CLI-doc check green.
- Residual contracts: C3 cache is serial-only (documented); C2 `update()`
  assumes the first `count_` items are unchanged and only appends (four audited
  sites; shorter lists fall back to a full rebuild); C6 assumes pads are
  immutable (true by construction; rippable via holes are repainted).
- Quality class: exact.
- Verdict: accepted.  Install with `openpda-b3.profdata`.

## 2026-11-20 - A3 - packed 32-bit cell record (accepted)

- Final delivery: `build/openpda-route.exe`
  SHA-256 `93CA053993AC58CB207A4FFD3A515E30657EBCD53D036CD0FD95AE90A2C7F704`;
  profile `build/openpda-a3-retrain.profdata`
  SHA-256 `6A43837F5C6549B875D796650DF031D2E55461D3536FAB24B9E48EFC07323AFD`.
  A second `-Profile` build reproduced `93CA0539...` byte-for-byte.
- Layout: `Grid` stores `L*N` u32 cells (`occ` 0-7, `fixed` 8-15, `hist`
  16-31).  `cell_word_occ/fixed/hist`, `pack_cell`, `with_cell_*`,
  `Grid::cell_*`/`set_cell_*`; `CellLane`/`CellLaneRef` keep the old
  `grid.occ[i]` syntax for tests and `planner.cpp`.  `GridData` holds the
  storage and the copy/move rebinds the views.  All raster/field/router/
  poison/hist sites converted.  GPU kernel unchanged: packed cells are
  unpacked into the existing raw image on upload; the E0 cache proof uses a
  packed host shadow (one 4-byte/cell memcmp plus the via memoirs).
- Exactness: four board SHA-256, opens and every counter identical; STM32 DRC
  4/31 identical; GPU `--gpu --gpu-min-area 100000` same hashes,
  `backend=gpu-delta`, no self-check rejection.
- A/B (both sides retrained in-session, 8 paired rounds):
  STM32 signals -2.75%, STM32 GND -5.65%, Hades signals -4.87%,
  Hades GND -3.08%; net -0.47 s; field -1.9% to -6.5%.  A/A control (same
  binary retrained twice) 0.2-1.4%, so the win is 3-6x layout noise.
  Peak RSS +4% on STM32 signals, <=1.3% elsewhere.
- Premise correction: the old three planes were already 1+1+2 = 4 bytes/cell,
  so A3 does not shrink the footprint; the win is fewer random streams (the
  L-layer via scan drops from 2L to L loads), and the 10-20% expectation was
  too high.
- Tests: new `test_packed_cell_lanes` (word round-trip, lane independence,
  three-plane shadow after make_grid/build/mark/block/poison/hist decay, copy
  independence) and `test_packed_field_matches_three_plane` (12 field
  configurations vs an independent three-plane Dijkstra, plus a windowed
  field).  Full suite green under LTO and no-LTO: geom 81, kicad 97, raster
  186, field_gpu PASS (306-case matrix), select 17, planner 21, router all,
  region 23; pytest exit 0; CLI-doc check exit 0.
- Quality class: exact.
- Verdict: accepted.  Install with `openpda-a3-retrain.profdata`.

## 2026-11-20 - A4 - window-local distance buffer (exact, rejected, reverted)

- Candidate: `build/openpda-route-a4-dev.exe` `4AF7F3FB...` (dev);
  no delivery/retrain was built because the dev gate failed on all phases.
- Design: public `FieldWindow`/`DistView` with one indexing formula for plane
  and window layouts, one-cell `kDistInf` border, outside-window reads return
  `kDistInf`; field CPU/GPU host copy, trace-backs, source scans,
  `field_is_sound`, `certify_sealed` and every router `DistPlane` converted.
- Exactness: four board SHA-256 and every counter identical; GPU parity on 28
  window-local cases plus the 306-case matrix, 0 rejections.  New tests were
  written and reverted with the change.
- Dev A/B (both `-SkipPgo`, paired, medians): STM32 signals +5.85%, GND +4.80%,
  Hades signals +4.15%, GND +2.87% wall; `--threads 1` +2.5%...+6.2%.
  A/A control -0.10%...+0.31%, so the regression is 8-20x noise.
- Why: the level-0 window is 62-89% of the plane on these boards (the union of
  source and all target clusters), so only 11-38% of the fill traffic is
  removable, at most ~193 ms of 12.28 s field time (~1.4% of wall).  The
  per-pop window->storage mapping (two imuls plus coordinate subs on
  100-180M pops) costs more.  GND phases isolate it: 84-89% windows,
  `field_seconds` +4-5%.
- The exact implementation did cut peak RSS 33-49% on the signals phases
  (STM32 119->60 MB, Hades 192->128 MB); it is the verified mechanism for E2's
  memory goal, but not a speed win.
- Revert: pristine tree rebuilds the A3 dev binary `79A9422D...` and the
  delivery `93CA0539...` byte-for-byte; full suite green.  Delivery and
  profile untouched.
- Quality class: exact.
- Verdict: rejected; do not retrain for it (1.4% ceiling is below layout noise).

## 2026-11-20 - Batch 6 - E2 not applicable, E3/E4 outlining rejected

- E2 (memory ring): **not applicable on the two benchmarks.**  Peak RSS via
  `measure_peak.ps1` (100 ms `PeakWorkingSet64` samples, router process only):
  STM32 signals 123.7 MB, STM32 GND 28.5 MB, Hades signals 164.6 MB, Hades GND
  106.0 MB, against a 256 MB budget (64% max, 91 MB margin).  No code change.
  `--batch 28` on Hades signals peaks at 493 MB, but the cap bounds workers,
  not the result planes kept for the serial consumer; a schedule-preserving
  ring cannot shrink that.
- E3 (persistent pool): **rejected, reverted.**  A `WorkerPool` with the same
  work-claim counters/partition is exact, but the removable work is 1,851
  create+join helpers = ~34 ms over all four phases (0.28% wall); dev paired
  A/B net -0.29% with per-phase +/-2.6%, below A/A noise.  Adds process-wide
  pool lifetime and +4.2 MB RSS.  Reverted; tree rebuilds the delivery
  byte-for-byte.
- E4 outlining: **rejected, reverted.**  The four never-executed stages
  (plan/pack/window/LNS, 923 lines) were moved into immediately-invoked
  `noinline, cold` closures.  Exact on all four boards (only `plan.seconds`
  differs at 1e-7 s), but the isolated retrained A/B gives STM32 signals
  +1.66% against a -1.59% Hades GND; the "both boards improve" gate fails.
  A real extraction into named functions (the blocks capture ~20 locals and
  lambdas) is the large refactor the item excludes and was not attempted.
- Final tree: delivery source again; `-SkipPgo` rebuilds `79A9422D...`, the
  frozen-A3-profile rebuild reproduces `93CA0539...` byte-for-byte.  Full
  suite green (geom 81, kicad 97, raster 186, field_gpu PASS, select 17,
  planner 21, router all, region 23); pytest exit 0; CLI-doc check exit 0.
- Quality class: exact (for the rejected candidates too).
- Verdict: E2 not applicable; E3/E4 outlining rejected.

## 2026-11-20 - campaign close - exact-only optimization pass

- Delivery: `build/openpda-route.exe`
  SHA-256 `93CA053993AC58CB207A4FFD3A515E30657EBCD53D036CD0FD95AE90A2C7F704`,
  profile `build/openpda-a3-retrain.profdata`
  SHA-256 `6A43837F5C6549B875D796650DF031D2E55461D3536FAB24B9E48EFC07323AFD`.
- Accepted (exact, measured): E0 GPU parity, E1 instrumentation, A1 fast
  division, B1 wasted-field skip, E4 retrained PGO, B2 sealed windows, A7 single
  dist fill, A5 source bitset, B4 zero-pass stop, A6 heap pool, A8 seal
  coordinates, C4 deferred incumbent, C3 cell cache, C6 pad guard base, A3
  packed cells, C2 append path, C1 index (exact, no wall win), C7/C8 cleanup
  (not credited).
- Rejected/reverted (exact but no win or not proven): A2 (delivery regression),
  A4 (2.5-5.9% slower; 1.4% ceiling), B5 (not proven), B6 (RSS), C2 dense
  bucket, C5 band rebuild (0.3%), E3 pool (0.28% ceiling), E4 outlining
  (STM32 regression).  E2 not applicable (RSS 28.5-164.6 MB vs 256 MB).
- Excluded by the quality red line: B3 (non-exact without a stronger
  certificate), D1-D4 (schedule/tie-break/GPU dispatch changes).
- Cumulative single-run vs the P0 entry (different windows, not a controlled
  A/B): STM32 signals 0.55 -> 0.45 s, STM32 GND 1.04 -> 0.64 s, Hades signals
  8.9 -> 5.13 s, Hades GND 6.4 -> 5.00 s, approximately -18% / -38% / -42% /
  -22%.  The controlled evidence is the chain of paired two-tier A/Bs in the
  entries above; all four board SHA-256 remain exactly the P0 hashes.

## 2026-11-20 - repository cleanup and bug audit

- Removed the accumulated native toolchain scratch: every `build_*`
  object directory, the one-off `build` binaries/objects/patch scripts,
  anonymous probes, generated profraw files, retired GCC/CMake files
  (`build.ps1`, `CMakeLists.txt`, `GCC_AVX_STACK_BUG.md`,
  `CXX26.md`, `gcc-issue/`, `cxx26_probe/`) and the old Ansys Q3D/SI-PDN
  experiment outputs.  The build scripts, the two pinned benchmark fixtures and
  the sources/docs are kept; `build/` now holds only the delivery, the
  frozen profile, the P0 backup and the five durable build/tooling scripts.
- `.gitignore` fixed: the Python `build/` rule was matching `build/` and
  hiding the build scripts.  It is now anchored (`/build/`), and the native
  output rules unignore `build_llvm.ps1`, `build_tests_llvm.ps1`,
  `build_cubin.bat`, `sync_cubin.py` and `embed_cubin.py` while ignoring every
  binary/object/profile and `build_*/` directory.
- Bug fix: `ItemIndex::append` reported success for a same-size span at a
  different address, which could keep the old cell/bucket cache after a
  `swap`/copy.  It now refuses that unprovable case so `update()` rebuilds;
  a self-check block covers it.  Removed the dead `box_area` parameter/field,
  the unused `compute_job_field` options parameter, an unused `Rules` in the
  self-check, and the shadowing local names in the hole check and pack stage.
- Delivery retrained on the cleaned source: `build/openpda-route.exe`
  SHA-256 `88924DCA5A4EC6A3F7173117F2C7B4F5AD83B66CD42EC81D7F77BFF7AF308628`;
  profile `profiles/openpda-clean.profdata`
  SHA-256 `38880242AF97F7B748EFD632C034EA24E9895EA28B3989519C1787463551F25C`.
  A second `-Profile` build reproduced `88924DCA...` byte-for-byte.
- Exactness: all four board SHA-256 unchanged (`A62C1C13...`, `11F39963...`,
  `1DFAB4B4...`, `60C8BE64...`), opens 48->0 / 26->1 / 160->6 / 98->4, STM32
  DRC 4/31.  Tests: full Clang suite green under LTO and no-LTO; pytest and the
  CLI-doc check green.
- Performance: 3 paired rounds of the retrained delivery vs the previous
  `93CA0539...` delivery: STM32 signals -1.07%, STM32 GND +0.78%, Hades phases
  unchanged in the bench parser resolution.  Within noise; no board change.

## 2026-11-20 - audit retrain - layer-cell overflow guard

- Follow-up to the cleanup retrain `88924DCA...`: `make_grid` checked only
  `W*H <= INT_MAX`, while every field index is an `int` and the hot routines use
  `plane = L*N`.  A thick stack on a board with `W*H` just under `INT_MAX` would
  overflow `plane` before the allocation.  The guard now rejects
  `L*N > INT_MAX`; `test_grid_shape` covers an N~269 M, L=8 board that must
  throw before allocating.
- Final delivery: `build/openpda-route.exe`
  SHA-256 `FB6C22BD099E8CA1C796EA69E25F6D078124BCCA935C3DDBF02ECE45A18B704C`;
  frozen profile `profiles/openpda-clean.profdata`
  SHA-256 `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`
  (versioned under `profiles/`, not in the ignored build directory).
  Source hash `27218591FB90E79F47ED05C50845B065F77627F4655398D5958F9248FAD0C68E`;
  a second `-Profile` build reproduced `FB6C22BD...` byte-for-byte.
- Exactness: four board hashes unchanged, opens 48->0 / 26->1 / 160->6 / 98->4,
  STM32 DRC 4/31.  Full Clang suite green under LTO and no-LTO; pytest and the
  CLI-doc check green.
- Performance: the guard is not taken on either benchmark; the retrain is the
  only layout change.  STM32 signals/GND stayed within the A/A band.

## 2026-11-20 - split from OpenPDA into an independent project

- The router tree was moved from `OpenPDA/native/` to the sibling
  `OpenPDA-Router/` project.  Sources are now `src/` + `include/`, tests (and the
  pinned STM32/Hades fixtures) are under `tests/`, benchmark drivers under
  `bench/`, and the durable build/tooling scripts under `build/`.
- Paths in the build/bench scripts and docs were rewritten for the project root
  (`parents[1]`, no `native/` prefix).  The only optional cross-project
  consumer is OpenPDA's `pcb_pipeline`; the Python router and its integration
  benchmarks stay in OpenPDA.
- New delivery: `build/openpda-route.exe` SHA-256
  `DF5EC1D46B743D3E543915CA63BB56A8A186BB56FCB95178399C6CA6EE23C2E6`;
  same frozen profile `profiles/openpda-clean.profdata`
  SHA-256 `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`.
  A second build from this checkout reproduced `DF5EC1D4...` byte-for-byte.
  The SHA differs from the pre-split `FB6C22BD...` because the compiler embeds
  the source path; the source bytes and profile are unchanged.
- Exactness after the move: STM32 signals/GND `A62C1C13...` / `11F39963...`,
  Hades signals/GND `1DFAB4B4...` / `60C8BE64...`; opens 48->0 / 26->1 /
  160->6 / 98->4; STM32 DRC 4/31.  Full native suite green (LTO and no-LTO).

## 2026-11-26 - Stage 5 - N32 bounded fine-grid experiment

- Delivery `AA1CBBBCC0776D65C97C6D02031AE7B0B46948A824189556A9C5D21BFCB46AA9`.
  Frozen Clang PGO profile `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`.
  Two PGO+LTO builds matched byte-for-byte.
- Board: N32-Control Rev F, `CD72D9233EE19AF7B67AEB5B9F42E9E0420B922CA231D534F74BDB692BB3879A`.
  Run `python bench/stage5_n32.py --router build/openpda-route.exe --out-dir build/n32-stage5-replay`.
  The same prepared SWCLK input, rules and binary were used both times.

| Case | Settled cells | Field compute | Process wall | Router opens | KiCad opens / DRC / parity |
|---|---:|---:|---:|---:|---:|
| Whole-board 0.025 mm | 878,210 | 0.05 s | 0.13 s | 0 | 0 / 0 / 0 |
| 0.025 mm with `RECT:20,2,34.5,17.5` | 373,586 | 0.03 s | 0.17 s | 0 | 0 / 0 / 0 |

- Both fine-grid variants produced
  `DE27237E34E44C8D4CF9B4DB07FF956F659F524249784998FA00EF720E16877A`.
  Both used two vias and 22.063 mm of bottom-layer copper. The 0.05 mm
  control had one open. The bounded search settled 57.5% fewer cells.
- Verdict: accepted as an opt-in N32 functional result. This single
  process-wall observation supports no board-wide speed claim. The
  existing two-board performance history is unchanged.

## 2026-11-26 - Stage 5 - mixed SWCLK mesh and shortest-path tie experiment

- Delivery `7E741A28CA18CFC72E593F0FA65F49084F8E038F8E427A1780B65DC486A5876F`.
  Frozen Clang PGO profile `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`.
  Two builds with the profile matched byte-for-byte.
- Same Rev F SWCLK seed `623EF1E1241C4108731C47C0D9E423DEBE0D65AD2CD87CDCFC60FDA582D0DB43`,
  rules and via cost 85 across the three runs. Reproduce via
  `python bench/stage5_n32.py --router build/openpda-route.exe --out-dir build/n32-stage5-complete-replay`.
  Mixed window `26,14,31,19` uses 0.025 mm. The exterior pitch is 0.05 mm.

| Variant | Settled cells | Internal route timing | Via count | Bottom length | KiCad opens / DRC / parity |
|---|---:|---:|---:|---:|---:|
| Full 0.025 mm field | 878,210 | 0.048 s field | 2 | 22.063 mm | 0 / 0 / 0 |
| Mixed, default tie | 439,620 | 0.079 s route | 2 | 23.464 mm | 0 / 0 / 0 |
| Mixed, fewest turns | 439,620 | 0.086 s route | 2 | 21.506 mm | 0 / 0 / 0 |

- SHA-256 in table order:
  `DE27237E34E44C8D4CF9B4DB07FF956F659F524249784998FA00EF720E16877A`,
  `9CF61DC795F87230E61CDA2B02D6F0FB0B3F35703C1A5A26B32AFF2948517CE0`,
  `80BEAAC856EB7250CF9940F2D6E91D01571CBC1F8296118BEF2F2FA22A83D387`.
- The mixed variants charge identical track and via costs (9,836 and 170).
  The least-turn variant reduces the bends from 21 to 7 and the one-step
  segments from 3 to 0. Timing columns measure different code scopes.
- Verdict: completed the N32 functional comparison and retained both as opt-in
  modes. No wall-clock speedup or default routing change is credited.

## 2026-11-26 — Stage 5 global topology A/B on N32

The Rev F comparisons used identical stripped-net copies, fixed routing
rules and no ordinary passes. The available time and candidate limits
were equal within each comparison. The stage trades extra candidate
generation and selection work for more closed connections.

| Seed | Opens with legacy plan → topology plan | Generated candidates | KiCad new violations / parity |
|---|---:|---:|---:|
| PB1 and SWCLK | 2 → 0 | 0 → 6 | 0 / 0 |
| PB1 and ADC3 | 2 → 0 | 5 → 25 | 0 / 0 |
| ADC3 and ADC4 | 4 → 1 | 7 → 42 | 0 / 0 |
| ADC1–ADC4 and PB1 | 8 → 2 | 23 → 88 | 0 / 0 |
| ADC1–ADC4, PB1 and SWCLK | 10 → 0 | 21 → 82 | 0 / 0 |

The last case kept 50 refined corridor candidates and closed all 18 initial
opens. On the archived D1 input the topology stage retained
the starting board. Its only surviving candidate failed the transactional
gate. Exact optimality refers to the bounded candidate set.

The existing N32 regression produced 37 project board files, all byte for
byte identical to the previous Stage 5 delivery. Eight named route replays
also matched their SHA-256 values, field work counts and DRC results.
Both native test profiles passed including GPU parity, and two builds from
`profiles/openpda-clean.profdata` produced the same executable hash.
See [N32 experiment](PLAN_STAGE5.md#原路线的图论实验) and [artifact manifest](ARTIFACTS.md).

## 2026-11-26 — Stage 5 connected corridor and memo closeout

N32 Rev F ADC3/ADC4 tests used the same removed copper, manufacturing rules,
one candidate round and four candidates per net. Both cases emitted 16
candidates and 96 cross-net candidate pairs. The whole-board generation
produced 24 conflicts and connected corridors with reserved candidate
copper produced 16, a 33.3% reduction. This measures the conflict graph.
The corridor case spent more time on candidate generation in this run.
All four examined pairs produced at least three candidates.

The Rev D D1 recipe started with 43 KiCad unconnected items. Scoped
group repair and escape-via search reduced that to 42, then additive
connected planning reduced it to 41. The 26 inherited DRC violations
and zero schematic discrepancies matched the input, and protected copper
UUIDs and bytes were retained.

Both Clang native profiles passed, including GPU window parity. The two
frozen-profile builds matched. The earlier local integration replay
reproduced 37 board files byte for byte. See the three replay summaries
listed in [the artifact manifest](ARTIFACTS.md).

## 2026-11-26 — Remaining memo checks and N32 profile

Rebuilt the delivery with the N32 profile-generation workload covering
ordinary signal passes, automatic SWCLK refinement, connected planning
and measurements. The fresh build and the build from its frozen profile
had matching SHA-256. The Clang LTO and diagnostic suites passed,
including the GPU window matrix, outlet ranking, a priced legal branch
replacement and the tee centreline measurement.

The older N32 local replay retains all 37 board files byte for byte.
The topology comparison still closes the largest case from 10 open
connections with the legacy planner to zero with topology planning,
with no new KiCad findings. The additional N32 replay records single
object refill perturbations against a fresh baseline and checks the
genetic path gate with clean KiCad control cases. These are functional
and reproducibility checks. See [the three reports](ARTIFACTS.md#current-delivery).

## 2026-11-27 — CPU field, source reachability and genetic search

The [research memo](PERF_BACKLOG.md#2026-11-27-research-memo-and-execution-scope)
records the archived 104-run screen against delivery `5DB4F6FE…`. All four
stable output hashes and routing counters matched. On Hades GND, retaining
radix bucket capacity reduced growth events from 973,306 to 185 with identical
heap pops, but the four-round wall comparison regressed both STM32 phases.
Compiling a separate common-rule loop also produced mixed phase results.

The delivery experiment implements three native candidates. The ordinary
relaxation compares the stored distance against the 64-bit lower bound before
loading occupancy and history. Diagnostic overflow propagation retains its
existing checks. Serial target filtering uses a reusable source bitmap at
32,768 targets and 64 source entries, with at most four bitmap words per
target. Smaller and sparse workloads retain the ordered search. The inspected
Hades GND runs above 32,768 retained targets accounted for 1.128 s of source
preparation and filtering. The equivalent Hades signals cases accounted for
0.022 s. These times describe the original work.

`--stitch-source-proof` checks a conservative supergraph before each final
stitch field. Direction and window restrictions are relaxed in that graph.
Every legal field via either passes the general via guard or uses a fixed-free
exemption. The source walk includes both. Only a fully explored component
with no target can skip the field. The option defaults off to preserve existing
field-work counters. Native tests cover caged sources, shared terminals,
diagonal and via escapes, layer restrictions and the size cap.

Genetic search now copies a single project snapshot and reuses successful
KiCad reports by board SHA-256 within that invocation. Each trial reruns its
authorisation and requested path checks. The 13-trial N32 closeout made eight
native DRC calls including its input, reusing six reports. Every trial result,
the selected board and the winner matched the archived replay. The positive
and negative path gates both passed. These are functional measurements.

### Retrain and four-phase comparison

Clang 23.1.5, `/O2 /arch:AVX2 /MT -flto`. Baseline executable
`5DB4F6FE2EEA8B9F9ABA29040066B4E763B9FB51B803B66EEB93E79294CC3590`.
The combined source SHA-256 is
`ACCBB59FFBBB1852BE9E595F5F946E336B654886E7453BD6F02B040EB3F58B19`.
We trained that source on N32 alone (binary `5809E83C…`, profile `CF44F999…`)
and on N32 plus STM32/Hades (binary `F4531B7D…`, profile `802930C5…`).
Both the mixed training build and its frozen-profile rebuild produced
`F4531B7DB0447996CD5E754A28D739C88B6B5589F6F1C13451ED001C9303B4BA`.

Four interleaved rounds per candidate used identical phase inputs and the
default CPU thread count. STM32 used the two `perf_bench.py` phase commands.
Hades used the purpose order, fanout, rules, batch 7 and two cycles from
`hades_route.py` on the fixed stripped input without initial refill. Each GND
run used the matching pinned signals output. Times below are router wall
medians. The percentages are medians of the individual paired changes.

| Phase | Baseline s | Mixed s | Mixed vs baseline | N32-only vs baseline | Router opens |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.644 | 0.558 | −10.44% | −3.29% | 48 → 0 |
| STM32 GND | 0.929 | 0.834 | −10.38% | −9.35% | 26 → 1 |
| Hades signals | 14.716 | 11.024 | −25.92% | −15.89% | 160 → 6 |
| Hades GND | 14.685 | 11.347 | −25.05% | −19.83% | 98 → 4 |

All four board digests matched the historical controls, as did every
non-timing report field in default mode. Mixed beat the original in 15/16
pairs. Mixed vs the same source trained only on N32 gave −4.39%, +0.54%,
−5.23% and −2.74%. These are package-level measurements.

The separate three-round comparison of `--stitch-source-proof` against the
same mixed executable gave −27.39% on Hades signals (3/3 faster) and +4.97%
on Hades GND (1/3 faster). Hades signals reported fields 199 → 194 and settled
cells 117,473,996 → 102,186,934. STM32 GND reported 47 → 46 and 19,156,654 →
18,048,429. Nested cycles roll back some work counters. All output hashes
and every other non-timing report field were identical.

Independent fixed-input KiCad 10.0.8 DRC retained the class set and counts of
unconnected items (21 / 4 / 49 / 11, in table order). On the byte-identical
Hades outputs only the inherited `shorting_items` count fluctuated. The full
strip/refill/close workflow ended at 7 KiCad unconnected items on both sides,
270 vs 278 final violations. The entire difference was 68 vs 76
`shorting_items`. Every object in those pairs was a PTH pad already present
in its prepared input. All other class counts were identical. The independent
refills generated different input bytes. Full pipeline wall times of 39.2
and 56.2 s were collected during other verification work, outside the timed A/B.

LTO and `-SkipLto` native suites passed, including the GPU matrix on an RTX
4060 Laptop. All four N32 functional replays passed. The local / topology /
memo / closeout replay directories reproduced respectively 48 / 32 / 13 / 26
board files byte-for-byte against their archives. Raw reports and commands
for this run are under `build/perf-delivery-1795744383227`.

### Candidate decisions

A matched Clang `-SkipPgo` two-round screen compared `A23E4375…` with
`236F1764…`. The median paired changes in table order were −12.88%, −15.79%,
−29.16% and −29.81%. Both rounds reproduced every board and non-timing counter.

We also rebuilt each deferred variant on top of the combined source and the
frozen mixed profile. Against `F4531B7D…`, three paired rounds with retained
radix buckets (`92F4CF00…`) gave +16.96%, +15.79%, +9.80% and +21.40%.
The common-rule loop (`20146388…`) gave +0.59%, −4.81%, +2.97% and −2.74%.
Both reproduced the controls. Reject the bucket change for its wall regression
and the specialized loop for the inconsistent return on an additional hot loop.
The selected source retains the existing radix heap and a single field loop.

One additional working-set sweep sampled each process's Windows peak at 50 ms
intervals. The original delivery measured 124.34 / 29.82 / 168.30 / 107.91
MiB across the four phases. The selected delivery measured 123.28 / 30.36 /
168.47 / 108.05 MiB. Retaining radix buckets reached 115.14 MiB on Hades GND.

We also replayed both Hades phases on the *same* pre-refilled input from the
full workflow (`A4CAEFF47142936FE2452C0BC355D99D3FC331A344632A89B18383381C7BD66C`).
The original and selected executables produced byte-identical signals
(`F491B4410561BBDB873D43193E1DCA9CFEAEAF51830DD576A81EF13C145FC9C9`, 6 opens)
and GND (`8D8CF4BAFCF12397F7BFF473B94C4510F2D10B1B05928EE55F9C788D9ABFFD2A`, 1 open).
The 124 paired measurements and 16 working-set runs are in `paired.jsonl`
and `peak.jsonl` in the run directory. Per-phase native DRC is in
`fixed-drc.json`. The final benchmark comparison uses `gate.py timed 4` there.

Verdict. Install `F4531B7D…` as `build/openpda-route.exe`. Rebuilding from
`profiles/openpda-field-mixed.profdata` at its published path reproduced the
same binary. A post-install STM32 signals run reproduced `A62C1C13…` and
closed all 48 input opens. The previous executable remains available as
`build/openpda-route-memo-pgo.exe`. [Delivery manifest](ARTIFACTS.md#current-delivery)

## 2026-11-27 — Tenfold exploration, cold CPU routes

Control: commit `cd952181468720ec6c84ee51c4e25eba9801d9bd`, binary
`F4531B7DB0447996CD5E754A28D739C88B6B5589F6F1C13451ED001C9303B4BA`,
frozen mixed profile `802930C5…`, i7-14700HX, 28 logical processors.
Each phase runs in a fresh process. Both executables receive identical board
bytes, rules, budgets and options. The phase harness checks all four output
SHA-256s and every non-timing report field. The [benchmark instructions](bench/README.md)
give the command. Raw comparisons are local under `build/tenfold-1795746636174/`.

### Prototype screens

| Prototype | Rounds | Four-phase paired speedup | Experiment |
|---|---:|---:|---|
| Exact 256-key page with radix overflow | 1 | 0.77× | Keep 32-bit cell IDs for near keys and LIFO order for ties. |
| AVX2 eight planar neighbours | 1 | 0.88× | Compute all improvements together and publish them in scalar order. |
| Lazy row costs | 1 | 0.89× | Precompute occupancy, entry cost, window edges and via permission on visited rows. |
| AVX2 plus paged queue | 1 | 0.82× | Combine vector relaxation and near-key stacks. |
| Lazy row costs plus paged queue | 1, then 2 | 0.92×, then 1.47× | Large timing variation merited a mixed-PGO retrain and another control. |
| Prune geometry and island-membership cache | 1 | 0.74× | Screened on exact geometry and existing net order. |
| Incremental connected components | 2 | 1.21× | Process appended members and reset the partition on index rebuild. |
| 64-cell bit wave, additive fields | 2 | 1.15× | Other field specifications use the baseline solver. |
| Bounded bit wave with exact rip/history overflow | 4 | 0.70× | Combine bit masks at equal distance, retaining tentative distances above the stop radius. |
| Short distance-ring with per-word proposal merging | 2 | 0.77× | Aggregating overlapping proposals passed distance and counter differentials but cost more wall time on all four phases. |
| Retrained row costs, paged queue and incremental components | 4 | 1.22× | Faster in 4/4 rounds. Range 1.20–1.37×. |

One-round screens identify hypotheses. They do not support release decisions.
The initial overlays reused the release profile. Clang can discard counts
when a hot function's control flow changes. Both row/queue/component
finalists were retrained on the mixed workload before their paired runs.
In the four-round screen a second instance of the identical control binary
gave 0.86× against the first. All screens in the table matched the controls.
The original queue differential compared 2,259,424 exact pops; two AVX2
variants matched 2,200 synthetic fields including diagnostic limits and
overflow states. The bounded bit wave matched 800 random fields with and
without rip, and another 800 under forced memory pressure. For Hades signals
the first row/queue/component package used 236.8 MiB peak working set in
a separate sweep, against 167.8 MiB for the release.

### How much repeated work is available?

A diagnostic executable recorded only actual cold-process CPU field calls.
The full-input fingerprint used shape, physical grid planes, masks and
policy, and ordered seeds and sources. STM32 signals/GND and Hades
signals/GND had respectively 53 / 47 / 225 / 126 calls and **zero** matching
full inputs, even counting overlapping calls. On adjacent calls whose
physical grid changed, the unchanged fractions of aligned 32×32 all-layer
tiles were 98.40% / 99.19% / 98.81% / 99.60%. Geometry equality can support
reuse of local costs. A distance also depends on sources and incoming paths.
The probe reproduced every board and non-timing field. Its hashing overhead
was excluded from every speed measurement.

The prepared-row candidate retains the original graph, cell IDs, radix
insertion order, source-selection rule and traceback. Small fields, diagnostic
limits and unsupported restrictions remain on the general loop. After 8,192
settled cells an eligible two- or four-layer field can prepare rows on demand.
The retained implementation caps all worker row storage, including flags,
at 64 MiB per process. Declining storage continues the same heap and distance
plane. The incremental geometry index preserves ascending group and member
order and discards cached components on a full rebuild.

A second diagnostic fingerprinted **the solved distance planes**, including
tentative values above the stop distance. For each field the per-tile count
of finite cells at or below the stop distance equalled its actual CPU settled
count. All 451 fields passed this check and all four boards matched again.
For each tile we searched all previously completed fields in the same route
process. Empty untouched tiles contribute zero to the denominator and numerator.

| Fraction of settled cells in matching tiles | STM32 signals | STM32 GND | Hades signals | Hades GND |
|---|---:|---:|---:|---:|
| Same position, physical tile, field policy and all output distances | 52.81% | 36.20% | 24.56% | 45.72% |
| Same position and all output distances, ignoring input differences | 52.81% | 44.92% | 30.88% | 55.06% |

These are hindsight matches against an unlimited archive. A useful cache
would still have to establish equivalence before solving. On Hades signals
even the first oracle covers less than a quarter of the settled cells. A
follow-up tile engine should measure the cost of evaluating local boundary
transfer functions for *different incoming distances*. Replaying a previously
solved whole tile alone cannot account for the work reduction sought here.
Probe summaries are in `build/tenfold-budget/{reuse,tileoracle}/summary.json`.

### Retained research build and six-round gate

The retained code combines exact near-key stacks, row preparation and
incremental connectivity. Both row flags and costs share the 64 MiB
reservation. The original release remains installed for OpenPDA. The
separate research executable is `40BCB0B663CFAA429D9BD4A476899CC31C98FDB33F1A775278ABF5CBF8278EA6`.
It was built twice with the same frozen mixed profile, `29C8DFE5…`.
The [artifact manifest](ARTIFACTS.md#tenfold-research-build) contains the full
hashes and rebuild command.

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate trial build/openpda-route-tenfold-r1.exe --rounds 6 --out-dir build/tenfold-replay
```

| Fixed phase | Release median s | Trial median s | Median paired speedup | Peak working set, release → trial MiB |
|---|---:|---:|---:|---:|
| STM32 signals | 0.431 | 0.326 | 1.320× | 123.88 → 139.67 |
| STM32 GND | 0.635 | 0.479 | 1.324× | 29.91 → 38.85 |
| Hades signals | 5.525 | 4.174 | 1.346× | 168.43 → 222.75 |
| Hades GND | 5.079 | 4.192 | 1.222× | 108.31 → 132.02 |

The median sum of the four phase times was 11.638 s for the control and
9.160 s for the trial in this measurement window. The six paired total
speedups were 1.267, 1.303, 1.264, 1.316, 1.274 and 1.269, for a median
of **1.272×**. All 24 phase pairs improved. Including process startup, I/O
and shutdown gave a median paired total speedup of 1.265×. Peak working sets
come from a separate 50 ms sampling sweep. The 10× target for this window
was 1.164 s. Hades GND alone retained a median lower bound of 1.281 s
outside field compute, including 0.404 s of prune in the research build.

All timed output digests and all non-timing report fields matched the release.
Fixed-input KiCad 10.0.8 DRC gave 21 / 4 / 49 / 11 unconnected items with
the same class sets. All individual class counts outside inherited Hades
`shorting_items` were identical. The two independently refilled, full Hades
workflows each ended with 7 unconnected items. Both LTO and diagnostic native
suites passed including GPU parity, the prepared-row handoff and the append,
reorder, replacement and deletion connectivity cases. The four N32 replays
matched 119 archived board files byte for byte. Raw outputs are in
`build/tenfold-1795746636174/verified-final`, `verified-quality` and the four `verified-stage5_*`
directories. Timing is for ordinary cold routes with the original batch,
passes, resolution and CPU backend.

In two additional matched `-SkipPgo` rounds, `236F1764…` → `21531ECF…`
gave 1.606× overall (1.855× / 1.800× / 1.758× / 1.416× by phase). The
six-round PGO result above is the comparison to the actual shipped binary.
Peak working set remained below 256 MiB on both performance boards. The
independent full Hades KiCad runs ended at 262 vs 254 violations; the only
class count that changed was inherited PTH `shorting_items`, 60 vs 52.

Verdict: retain the prototype on the exploration branch with its separate
binary and frozen profile. Tenfold end-to-end speedup remains open.

## Tenfold exploration, second round (2026-11-27)

The incremental control is `87ce864`, mixed-PGO binary `40BCB0B6…`. The
original tenfold target continues to use release `F4531B7D…`. Both controls
use the same two pinned inputs, routing options, and four phase hashes.
The branch continues to preserve all non-timing router report fields.

### Screens against the first research build

| Candidate | Paired four-phase speedup | Measurement |
|---|---:|---|
| Predecessor dominance, specialized directions | 1.117× | Two rounds. Skip neighbours already offered at equal or lower cost by the predecessor. |
| Dynamic mask for the same proof | 1.092× | Two rounds. Same insertion order. |
| Dominance plus a distance lower bound | 1.120× | Two rounds. Reject a dominated tentative distance before reading the destination fee. |
| Prepare a 128×8 tile with a one-cell halo | 1.006× | Two rounds. With the dynamic dominance mask, 1.068×. |
| Copper/pour contact graph for prune trials | 1.015× | Two rounds. Hades GND prune fell from 0.296/0.289 to 0.169/0.170 s. |
| Contact graph plus sorted bounding-box sweep | 1.013× | Two rounds in a second panel. Hades GND prune took 0.143/0.142 s. |
| Fused source collection and target exclusion | 1.036× | Two rounds. Preserve original traceback order and reproduce the sorted field-source list. |
| Reuse exact border runs and paint disjoint row bands directly | 1.011× | Two rounds. Hades GND improved 1.047×. |
| Combined lower bound, dominance, sweep graph, source and raster | 1.210× | Two rounds with the original research profile. |
| Target-side run count for proven exhausted final stitch | 1.178× | Two rounds; board digests and even field/settled counts matched. |

The Hades GND diagnostic attributed 294 ms to constructing 109 inline
source sets and another 133 ms to source exclusion over 20.3 million targets.
Ordering clusters by nearest bounding box took only 4.6 ms. Diagnostics ran
separately from the timed screens. The retained prune implementation uses
the bounded contact graph. The optional sweep's extra neighbour lists
bought approximately 0.03 s of Hades GND prune in the initial screens.

### Exact block transfer with changed boundary prices

Three prototypes applied a min-plus transfer on open 8×8 blocks. The first
relaxed a planar block analytically using octile distance. The second grouped
all eligible layers and propagated through actual permitted via sites. The
third cached a relative transfer row keyed by the full local via-site mask
and incoming coordinate, so a different incoming price could reuse the row.
Each reconstructed the exact tentative shell beyond the early-stop distance.
All three matched the four stable output boards and counters, and the full
distance planes on 144 large synthetic fields apiece.

The planar prototype measured 0.925× in one screening round. In two-round
screens the multilayer version reached 0.909× and sparse row reuse 0.955×.
Independent instrumentation found 55,824 hits in 123,340 partial-via row
lookups. Only 63,349 of 951,412 macro activations (6.66%) qualified for a
sparse update, and 107.17 million scalar pops remained after handoff. Those
are actual transfer events. They are distinct from the earlier hindsight
tile-output oracle. The measured versions remain isolated experiments.
Raw board runs are under `build/tenfold-round2-1795749329676`. The operator differentials
and trace summaries are in `build/tenfold-next-tiles`.

### What the retained implementation proves

In the prepared-row solver, each successful step tags its queue entry
with the arrival direction. An adjacent cell shared with the predecessor
already has a path costing at most 14 plus its own entry fee. The two-step
path through the current cell costs at least 20 plus the same fee. The
comparison is valid for the uniform planar movement rules handled by that
loop. A through via already offers every legal layer at the same position,
so another immediate via cannot improve the price, including a zero-price
via. Untagged entries at handoff offer every usual move. The remaining
relaxations keep their original insertion order. An independent differential
covered 248 fields and 5,526,740 complete distance values, both before and
after early stopping.

Prune maintains a bounded copper/pour incidence graph per net and scan
round. A removal changes one node, and a trim recalculates its incident
contacts. It projects the changed component when the saved partition is
current and a trim cannot join a different component. A dense graph or
an inconclusive local check uses the whole-net path. Both connectivity
signatures remain part of the gate. A dense-contact regression forces the
graph budget to be exceeded. Source preparation retains the original
traceback enumeration and generates the sorted unique field inputs once.
Raster workers paint disjoint destination rows in item order and replay
border runs only for the same grid geometry and rules.

For eligible whole-board final stitches, a bounded source proof first
establishes disjointness. A target-side breadth-first traversal then counts
the actual reachable cells in 16-cell horizontal fragments. Each shell
adds at most sixteen physical edges to a witness path. The maximum legal
edge price gives a conservative bound on that path's cost. If it can reach
the infinity sentinel, or a rule is unsupported, the weighted field runs.
This optimization is confined to a caller which consumes only the failure
verdict and the field-work count. The explicit `--stitch-source-proof`
mode retains its earlier skip semantics. In 256 additional synthetic
weighted fields, 218 certificates counted 659,338 cells exactly, and 38
cases deferred. Each successful count matched both the full weighted
distance plane's finite cells and the original settled count.

### Second-round quality and reproducibility

Clang 23.1.5 `/O2 /arch:AVX2 /MT -flto`, trained anew with `-TrainMixed`.
The training build and frozen-profile rebuild both produced
`CFB44496F8A9A4ADF2AC6942D985538DEFB12CD269DC2621F3B906FEFBC48C01`
from native source hash `301C9F5A541B844E1D6E3A79310E21951085DF7CFE6520876EC950DCC9394DE2`.
Frozen profile SHA-256:
`B72445347BCB07FCF8B0914FC09FD6EB093AFC0126B157878C9076A58B361BDC`.
Both LTO and diagnostic native suites passed, including GPU parity and the
new exhausted-field and dense-prune cases. The updated 197-check raster
suite also passed under both profiles. All four N32 functional replays
reproduced 119 archived board files (48 / 32 / 26 / 13).

KiCad DRC on the fixed four phase outputs retained the same class sets,
non-shorting class counts, and 21 / 4 / 49 / 11 unconnected items. The two
independently pre-refilled full Hades pipelines ended with 7 unconnected
items. Final violation totals were 250 (first research build) and 290
(second). The entire difference was inherited PTH-pad `shorting_items`,
48 vs 88. On the *same* pre-refilled input (`2DA6BDE5…`), both binaries
produced identical signals (`C0DFCE29…`) and GND (`DA59BE13…`) boards and
non-timing reports. See `quality/summary.json`, `full-r{1,2}/hades/final_drc.json`
and `same-refill/summary.json` under `build/tenfold-round2-1795749329676`.

### Final interleaved benchmark

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate previous build/openpda-route-tenfold-r1.exe `
  --candidate trial build/openpda-route-tenfold-r2.exe --rounds 6 --out-dir build/round2-replay
```

| Phase | Release median s | Round 1 median s | Round 2 median s | Speedup vs round 1 | Speedup vs release |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.513 | 0.395 | 0.316 | 1.237× | 1.627× |
| STM32 GND | 0.774 | 0.566 | 0.463 | 1.219× | 1.661× |
| Hades signals | 8.523 | 6.337 | 3.531 | 1.847× | 2.424× |
| Hades GND | 7.742 | 6.073 | 4.185 | 1.429× | 1.824× |

In the same measurement window, the medians of the four-phase sums were
17.681 / 13.541 / 8.479 s for release / round 1 / round 2. The primary
metric is the median of the six paired total ratios. Round 2 achieved
**1.569× over round 1** and **1.993× over the release**. The six release
ratios were 2.010, 2.207, 2.032, 1.973, 1.862 and 1.976. All 24 phase
pairs improved over release and 23/24 over round 1. Including process
startup and I/O gave 1.976× over release. Two matched `-SkipPgo` rounds
compared `21531ECF…` to `F35B6BFF…` and gave 1.476× over round 1.
All phase boards and non-timing reports matched in both tiers. A separate
four-phase run of the explicit `--stitch-source-proof` option also matched
round 1 in every board digest and non-timing report field.

Hades signals stitch went from 1.901 to 0.126 s versus round 1. Hades GND
prune went from 0.709 to 0.347 s. The peak working sets for round 2 were
142.82 / 37.24 / 222.56 / 134.29 MiB, compared with 136.97 / 38.62 /
224.82 / 132.20 MiB for round 1. These were separate working-set samples.
In the six timed rounds, Hades GND alone still spent at least a median 1.012 s
outside field compute. The tenfold target for all four phases was 1.768 s.

Retain round 2 on the research branch with its own binary and the new frozen
profile. The production pipeline continues to use `F4531B7D…`. Per-round
timings are in `final-ab/samples.jsonl`, the default counter and DRC audit in
`quality/summary.json`, and the cross-baseline analysis in `results.json`.

## Tenfold exploration, third round (2026-11-27)

The incremental control is research commit `4e0e3cd`, binary `CFB44496…`,
frozen mixed profile `B7244534…`. The original tenfold target remains the
`F4531B7D…` release. The two-board CPU gate uses the original net order,
costs, windows and budgets. The output hash and every non-timing report
field must match. The following are short paired screens against round 2
using its frozen profile. The final source was separately retrained.

| Experiment | Four-phase speedup | Observation |
|---|---:|---|
| Drain one distance group in LIFO order | 1.098× | Positive edge costs prevent new entries into the current group. |
| Group drain with prefetch | 1.133× | Prefetch the distance and entry for a cell five items ahead. |
| Group, then sort by arrival direction | 0.884× | Redistribution cost outweighed branch savings. |
| Eager row preparation | 1.048× | Preparing the complete active window spent time on unused rows. |
| Switch to fully prepared rows after 75% coverage | 1.146× | Extra hot-loop specialization produced mixed phase results. |
| Settle interior zero-price seeds in bulk | 0.983× | On Hades GND, 13,148,629 seeds qualified but checking neighbours and via legality added work. |
| Prune leaf or equivalent-neighbour certificate | 0.891× | The extra adjacency checks failed to improve prune or total wall. |
| Count failed main-pass window fields | 1.111× | Reconstruct the precise reachable support and seal status before widening. |
| Group drain, prefetch and counted windows | 1.277× | Two rounds. A later screen in a different timing window gave 1.144×. |
| AVX2 support-plane construction | 1.155× | Same later panel as the 1.144× scalar combination. Keep the scalar implementation. |

The retained heap drains equal-cost groups in the original order. A zero-cost
via can push into the current group, so such fields keep the individual-pop
path. Diagnostics and unsupported restrictions likewise use the existing
general loop. Each valid seed will be settled at cost zero. Large initial
groups can enter the prepared-row loop immediately.

The ordinary inline and precomputed window ladders now use a decision-only
count for eligible failures. The source exclusion check uses a small budget
of 256 cells; a missing certificate executes the ordinary weighted field.
A successful proof floods target support in the clipped window with a
finite-cost witness and checks the original artificial-edge criterion.
A passable target or any source outside the window prevents sealing.
Successful source picks always retain a complete numeric field for traceback.
The public numeric field computation continues to provide tentative labels
beyond its early stop. Parallel proof workspaces share a 32 MiB reservation
for window planes and event lists.

An instrumented run also executed the weighted reference at every certified
main-pass window. On Hades signals the 25 certificates accounted for
38,552,737 settled cells, and on STM32 GND one accounted for 1,111,902.
Every weighted count, source rejection and seal matched. Neither of the
other phases had a hit. In 600 additional random synthetic cases, 452
certificates accounted for 750,777 finite cells. The cases included 91
sealed windows, 20 with a reachable artificial edge, 341 with outside or
invalid terminals, and 148 fallbacks. The 88-field differential, including
zero-price vias and partially settled distance planes, checked 2,706,348
distance values plus counters byte for byte. Local traces and screen
summaries are under `build/tenfold-round3-1795779083042`.

### Parallel layer bands

An independent four-worker prototype processed one copper layer per
worker. An edge crossing layers costs at least the via price, so workers
can process an entire lower-price interval before exchanging via proposals.
If the closest source falls inside the last interval, the prototype counts
only the settled sublevel and restores the exact one-step tentative shell.
It does not reorder nets or their copper commits.

At the original via-width setting, the serial exchange variant measured
1.013× and the destination-owned parallel exchange variant 1.000× in two
rounds each. A separate real-board trace dispatched 43 Hades signals fields
and 107 Hades GND fields. The latter covered 83,405,598 settled cells in
377 bands. The implementation exercised real parallel work and reproduced
the controls, but did not deliver a reliable end-to-end gain.

The 16- and 48-price variants bounded extra work in the last interval and
stopped local pops above the newly discovered global source bound. Their
two-round screens were 1.039× and 1.056× over round 2. Both remained
experimental given the thread, synchronization and memory costs. The
destination-owned and narrower variants matched the independent synthetic
distance files, including costs above the early-stop distance.

### Third-round exactness gate

The retained Clang 23.1.5 `/O2 /MT /arch:AVX2 -flto` candidate was trained
with `-TrainMixed`. The training executable and frozen-profile rebuild both
produced `BCC3126AAFA681B1DD8E49EE189D0335D2D5846EA007B52E5AB881D2FD097660`.
The frozen profile is `B5B8683DF8E296D794F13682170F491259FA3AF2BA73C70D63CA06C70781D834`.
The source hash is `858B737BADA06E3FA52881FC6F5F2AAF044586C2385F718263BA34FC3CC5A5FB`.
Both native test profiles passed, including GPU parity. All four N32
functional replays passed and matched 48 / 32 / 26 / 13 archived boards.

Fixed-input KiCad DRC retained 21 / 4 / 49 / 11 unconnected items in the
four phases. The class sets and all counts outside inherited Hades
`shorting_items` matched. The independently refilled full Hades pipelines
both ended at 7 unconnected. Final violations were 250 vs 258, entirely
explained by inherited PTH-pad shorting findings (48 vs 56). Routing the
same pre-refilled input `3E75D841…` gave identical boards and non-timing
reports for signals (`CD3B7179…`) and GND (`B0BDEB07…`).

All four phase boards and non-timing reports also matched round 2 with
the explicit `--stitch-source-proof` option, which can skip an entire field.

The separate working-set sweep measured 136.19 / 37.02 / 221.46 / 133.93
MiB for round 3, against 143.70 / 37.05 / 211.46 / 133.82 MiB for round 2.
See `quality/summary.json` and `shared-refill/summary.json` in the run directory.

### Third-round interleaved benchmark

| Fixed phase | Release median s | Round 2 median s | Round 3 median s | Speedup vs round 2 | Speedup vs release |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.531 | 0.342 | 0.320 | 1.067× | 1.709× |
| STM32 GND | 0.815 | 0.493 | 0.445 | 1.102× | 1.828× |
| Hades signals | 9.736 | 3.177 | 2.617 | 1.245× | 3.846× |
| Hades GND | 7.885 | 4.586 | 4.101 | 1.130× | 2.066× |

The medians of the six four-phase sums were 19.680 / 9.020 / 7.496 s.
The primary metric takes the ratio within each round, then its median:
**1.198× against round 2, 2.783× against the release**. Round 3 was faster
on 23/24 phase pairs over round 2 and 24/24 over release. The six release
ratios ranged from 2.064× to 3.189×. Including router process startup and
I/O gave 1.198× and 2.746× respectively. KiCad ran separately.
Matched non-PGO builds (`F35B6BFF…` → `0E22FBA2…`) measured 1.162× over
round 2 in two rounds, with phase ratios of 0.944 / 1.003 / 1.488 / 0.964.
The incremental gain is workload- and profile-dependent.

The tenfold target in the six-round window was 1.968 s. Hades GND dominates
the remaining time, with a median 3.563 s in the pass loop and 0.347 s in
prune. Its median wall cost outside field computation was at least 1.032 s.

As a check on the spread of the release ratios, a separate four-round
two-binary comparison measured 2.600 / 2.425 / 2.286 / 2.379×, median
**2.402×**. Its individual phase medians were 1.671 / 1.892 / 2.980 / 2.106×.
Use both windows to describe the magnitude of the cumulative gain. The
confirmed result remains well short of 10×.

Retain the third-round research executable and frozen profile. The previous
research binary is archived as `build/openpda-route-tenfold-r2.exe`; the
production router remains `F4531B7D…`. The published research binary
reproduced the pinned STM32 signals board in a post-copy smoke run. The
three-binary and confirmation results are in `final-ab` and `confirm`:

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate previous build/openpda-route-tenfold-r2.exe `
  --candidate trial build/openpda-route-tenfold-r3.exe --rounds 6 --out-dir build/round3-replay
```

## Tenfold exploration, fourth round (2026-11-27)

The incremental control is `eff77a5` (`BCC3126A…`, mixed profile
`B5B8683D…`). The original release is `F4531B7D…`. All cold-process
screens used the two pinned boards and verified all four output digests
and non-timing report fields. The table gives median paired total speedup
against round 3. Initial two-round screens used the frozen third-round
profile, so code-layout effects can be substantial.

| Candidate family | Four-phase results | Finding |
|---|---:|---|
| Prebound queue destinations for straight, diagonal and via prices | 0.879×; with reserve 1.015× | Reserving capacity gave inconsistent rounds. |
| 1,024-key near page | 0.993× | A larger page did not improve the aggregate. |
| Group queue entries by arrival / spatial region at insertion | 0.965× / 0.790× | Splitting the stacks made insertion more expensive. |
| Defer costly heap entries, rebuild the frontier if the cutoff is crossed | 0.849–0.931× | Tried cutoffs of 512, 1,024, 4,096 and a rip-price-based cutoff. Tentative labels and counters matched. |
| Store a 24-bit tentative label alongside the prepared entry | 0.905–0.913× | Tested deferred writeback and write-through, preserving large prices in the original plane. |
| Build the first positive frontier from seed bit masks / contiguous seed runs | 0.899× / 0.935× | The regular zero-distance group was faster despite the exact reduction in individual edge proposals. |
| Cache one large target cluster, preserving order | 0.955× | Only six Hades GND calls met the large-cluster criterion. |
| Cache a whole net's seed union | 1.005–1.020× | There were 110 usable append-prefix hits in 116 Hades GND calls, but materializing the unfiltered union copied 38.28 million cells. Direct bitmap difference gave 0.995× in a four-round panel. |
| Cache pad/via scanline spans / all shapes | 1.067× / 1.060× | The pad/via version reduced Hades GND geometry work and was selected for retraining. |
| Suppress repeated through-via offers at the same coordinate | 1.094× | Splitting the destination word into entry fee and via flag in one load performed best in the initial screen. |

The analytic geometry, layer replication, neighbourhood permission masks,
open-region specializations and prefetch variants also passed the board
checks. None established a consistent whole-board advantage over the
selected mechanisms. Supplementing the existing profile with another
instrumented four-phase workload, using the normal batch sizes and Hades
net order, reproduced all four board digests during training. On identical
round-3 source the augmented profile measured 0.981× in four rounds.

### Why the retained changes preserve the search

All legal through-via edges at an XY coordinate have the same base price.
Their entering penalties depend on the destination layer. The first
settled layer therefore already offered the lowest possible price to each
other layer. Later layers cannot improve those offers, or the original
cell's settled price. The prepared loop clears its private outgoing-via
flags at the other layers. The grid used by other workers and by traceback
retains the original via permissions. A source prefetched before handoff,
equal-cost arrivals and zero-price vias obey the same argument.

A diagnostic which still executed the later offers observed 48,705,783
redundant layer-edge checks in Hades signals and 46,869,738 in Hades GND.
None improved a label. The retained field matched the previous complete
distance planes and early-stop counters over 88 synthetic fields, including
2,706,348 checked cell values (digest `C4A43B67…`).

The footprint cache records consecutive cell-index runs emitted by the
existing point-distance scan. A hit requires the same absolute geometry,
grid dimensions and pitch. Offsets are replayed only on the layers requested
by the current item. Hades GND had 3,165 hits out of 5,583 pad/via requests,
avoiding 15,686,197 point-distance evaluations and emitting 6,856,566
cell indices from spans. Direct indexing and limits on runs and cells
bound the per-worker table. These counts are work measurements; speed
comes from the separate paired executable comparison.

Local artifacts and scripts for this round are under `build/tenfold-round4-1795782767037`.

### Fourth-round quality and timing

The combined candidate `A261A5DF…` was trained on N32, STM32 and Hades
with `-TrainMixed`. Rebuilding with the frozen `7169E4CF…` profile produced
the same executable. Both the LTO and diagnostic native suites passed,
including GPU field parity. The four N32 functional suites reproduced all
48 / 32 / 26 / 13 archived output boards from round 3.

| Fixed phase | Release median s | Round 3 median s | Combined median s | Paired speedup vs release | Paired speedup vs round 3 |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.550 | 0.306 | 0.288 | 1.915× | 1.033× |
| STM32 GND | 0.785 | 0.415 | 0.430 | 1.844× | 0.996× |
| Hades signals | 9.175 | 2.636 | 2.606 | 3.410× | 1.015× |
| Hades GND | 9.907 | 3.900 | 4.149 | 2.362× | 0.988× |

In the six interleaved rounds the median four-phase sums were 20.497,
7.234 and 7.314 s respectively. Taking the ratio of sums within each
round gave **2.609× over the release** (range 2.322–3.247×) and **1.002×
over round 3** (range 0.937–1.117×). One experimental compile overlapped
part of this panel. A separate four-round comparison of just the combined
candidate and round 3 gave 1.037×, with the candidate faster in all four
rounds. Matched builds without PGO gave 1.092× in two rounds.
The tenfold target for the release panel was 2.050 s.

All four fixed outputs matched the manifest SHA-256 and every non-timing
report field. KiCad found 21 / 4 / 49 / 11 unconnected items and the
same DRC classes. The count of inherited Hades PTH-pad shorts varied
even on byte-identical boards. The combined candidate's fixed-phase
peak working sets were 142.53 / 37.18 / 224.22 / 134.14 MiB.
The published executable also reproduced the four board hashes and the
round-3 counters when both routers used `--stitch-source-proof`.

The two independently refilled Hades pipelines both finished with seven
unconnected items. Round 3 and the combined candidate had 275 and 259
violations, respectively, including 72 and 56 `shorting_items` between
existing PTH pads. Every other class count matched. Starting both routers
from the same refilled input `143F7403…` reproduced identical signals
and GND boards and non-timing reports. Whole-pipeline times in those two
single runs were 24.73 and 38.31 s, with router signals/GND times of
3.15/3.70 and 5.96/11.24 s. The fixed-input interleaved panel above
is the timing control.

A six-round head-to-head panel (`package-ab`) compared both freshly trained
packages against the same round-3 control. Via suppression alone measured
1.036×, and via suppression plus footprint caching measured 1.070×. The
combined build beat round 3 in all six rounds. Its paired ratio against
the via-only executable was 1.015×. Retain the combined research build.
The earlier 1.103× four-round screen in `finalists` used the via-only
executable.

A final four-round comparison used the published research executable and
the original release alone (`release-confirm`). Their four-phase totals
had medians of 8.230 s and 25.087 s respectively. The paired speedups
were 2.958 / 2.792 / 3.290 / 3.237×, median **3.098×**, or **3.034×**
including process startup and I/O. In phase order the paired medians
were 1.680 / 1.801 / 4.465 / 2.610×. The different release timings
in the two comparison windows account for much of the spread.

Run the three-executable gate from the repository root with a fresh output directory.

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate previous build/openpda-route-tenfold-r3.exe `
  --candidate trial build/openpda-route-tenfold-r4.exe --rounds 6 --out-dir build/round4-replay
```

### Cross-field distance repair experiment

On 110 Hades GND queries, the full-field comparison in `full-labels`
counted 77,764,489 settled cells in 32×32 tiles whose complete distance
planes already matched the previous query, out of 83,506,449 settled
cells (93.1%). That measurement had access to both answers. A separate
prototype actually maintained distances from one query to the next using
only the incoming grid, targets and search policy.

The prototype compares the effective entry fee, via eligibility and seed
bit at each cell. When a prior price loses its last valid predecessor,
the change propagates to its dependants. New or reduced prices then run
through the monotone queue. Positive edge costs prevent circular support
for a stale price. A final pass reconstructs the exact settled count and
one-step tentative labels at the new source cutoff. Two other variants
maintain distances up to a fixed price and run the ordinary solver if
all sources lie beyond that radius.

| Hades GND implementation | Labels invalidated | Repair queue pops | Queries answered within radius | Screening time |
|---|---:|---:|---:|---:|
| Full field | 42,990,480 | 50,150,029 | 113/113 | 10.64 s |
| Radius 384 | 3,651,655 | 2,700,425 | 60/113 | 9.62 s |
| Radius 1,024 | 8,878,642 | 7,928,597 | 103/113 | 7.65 s |

These are single-run router times with counters enabled. Cold full solves
and ordinary fallbacks are excluded from the repair queue-pop counts.
With radius 1,024, Hades GND spent 1.70 s building the effective graphs,
2.56 s maintaining cached distances including cold solves, and 2.16 s
projecting results or executing fallbacks. On STM32 GND, the three
screening times were 0.871 / 0.812 / 0.877 s. The diagnostic builds,
sources and per-query counters are under `build/tenfold-r4-incremental`.

Independent validation executed a cold full solve and an ordinary
early-stopped solve for each of the 39 STM32 and 113 Hades GND queries.
All three prototypes matched every cached distance in their declared
range, every returned label including the tentative shell, the stop price,
the settled count, the final board and the non-timing report.

The best screened radius (1,024) also ran in a separate three-round
interleaved GND comparison with tracing and verification disabled.
Median STM32 times were 0.450 s for round 4 and 0.895 s for the prototype.
Hades took 4.899 s and 7.137 s respectively. Paired speedups were
0.535× and 0.699×. Disabling distance reuse in the same prototype binary
also beat enabling it on both boards (enabled speedups 0.523× and 0.767×).
Retain these measurements as a rejected experiment. The published binary
uses the ordinary per-query field solver.

Even eliminating both GND phases completely would give a median paired
upper bound of 7.07× over release at the observed signals times in
`final-ab`. Hades signals alone took 2.606 s on the combined build
against a 2.050 s budget for all four phases at 10×.

## Tenfold exploration, fifth round (2026-11-27)

The control for this round is `dfce0a0` (research binary `A261A5DF…`).
The new opt-in CPU mode, `--focused-field`, targets successful single-net
searches on the current grid. It keeps the original Dijkstra costs, source
selection order, traceback, and geometry checks.

The solver starts with a 40-cell margin around the rectangle containing
all sources, intersected with the caller's search window. It seeds the
ordinary field with the targets inside that rectangle. Every path that
visits an omitted cell needs at least 41 planar moves from a source.
Each costs at least 10, including when the path changes layers. A local
winning price below 410 therefore certifies every equally cheap path.
At equality the solver must expand the window to retain outside ties.
Later trials use the same proof with their actual radius. An inconclusive
trial falls back to the caller's original window after at most three probes.

Only immediate serial picks and repairs consume focused labels. The
parallel job queue can reuse a precomputed field after other copper has
been committed. Such a traceback can consult fallback neighbours outside
the original optimal paths, so those jobs retain the ordinary field.
The public numeric-field API continues to return its original distance
plane. Each speculative Dijkstra run contributes its settled cells to
the work counter, including unsuccessful probes. Existing unreachable
certificates retain their equivalent counts. The default mode retains
the original counters.

### Candidate screens

All timings below use the two pinned boards. These two-round screens used
the frozen fourth-round profile and are separate from the retrained timings.

| Experimental search | Four-phase speedup vs round 4 | Decision |
|---|---:|---|
| Certified source window, including precomputed jobs | 1.663× | Four board hashes matched. Restrict use to fresh grids to protect stale-field traceback. |
| Certified source window on fresh grids | 1.652× | Retained and extended to immediate repairs. |
| Window spanning the nearest target, with reflected octile boundary bounds | 1.653× | More work per target with similar overall speed. |
| A* with an admissible octile estimate to the source box, on fresh grids | 1.664× | Comparable speed with a second relaxation loop. Including precomputed jobs raised Hades signals from six to seven router opens, so that variant failed the quality gate. |
| Forward multi-source search followed by reverse traversal of all tight edges | 1.086× | Preserved the boards on fresh grids. Reconstruction and fallback offset most of the savings. |

Two additional candidates accepted the first reachable local path without
checking the escape-price certificate. Each ran both phases on fixed
inputs and on its own preceding signals output. Both produced zero
router-created geometry violations. KiCad rejected the tradeoff. Starting
at radius 12 raised STM32 fixed-input GND unconnected items from four to
five, and Hades chained GND from 11 to 14. Radius 40 improved Hades
signals router opens from six to four and KiCad unconnected items from
49 to 48, but introduced an `isolated_copper` finding and two additional
STM32 GND `track_dangling` findings. Neither variant was accepted.

### Work and correctness

| Fixed phase | Round 4 / new default settled cells | Focused settled cells | Work removed | KiCad unconnected items |
|---|---:|---:|---:|---:|
| STM32 signals | 15,577,607 | 5,602,051 | 64.0% | 21 |
| STM32 GND | 19,156,654 | 9,299,851 | 51.5% | 4 |
| Hades signals | 117,473,996 | 94,664,821 | 19.4% | 49 |
| Hades GND | 85,267,879 | 36,189,130 | 57.6% | 11 |

The final candidate in both modes reproduced all four fixed board hashes.
Every non-timing report field matched except the documented work count
in focused mode. Both native Clang test profiles passed, including the GPU
parity matrix. A 360-case randomized CPU differential checked every tied
winning source and followed all tight predecessors across 7,291 optimal
cells and 3,519 branching ties. All 327 successful cases and 33 exhausted
cases matched. They included layer and direction restrictions, clipped
windows, zero- and high-price vias, soft-copper fees, and overflow.

On the four real phases, a diagnostic independently ran the original
field at each of 221 successful certificates, checked the winning source
set, and compared the prices on all optimal continuations from those
sources. All 160,662 visited path cells matched, including 113,133 with
multiple equal-cost choices. With the option enabled, the four N32
functional replays reproduced all 48 / 32 / 26 / 13 archived boards
from round 4. The local replay recorded 194 flag-enabled router invocations.

Fixed-phase peak working sets with the option were 141.47 / 36.37 /
223.70 / 131.89 MiB. The DRC class sets matched; the only count variation
on identical boards came from inherited Hades PTH-pad shorts. Independent
Hades refill and DRC finished at seven unconnected items. Round 4 and the
focused build reported 259 and 255 violations, respectively, including
56 and 52 inherited PTH-pad shorts. Starting from the same refilled input
`657A45F4…` reproduced identical signals and GND boards and routing
outcomes. The focused whole-pipeline run took 26.80 s, including KiCad,
with router signals and GND times of 2.57 and 1.98 s. Artifacts for the
experiments are under `build/tenfold-r5-focus`.

Clang 23.1.5 trained the final source with `-TrainMixed -TrainFocused`.
The training workload included N32 and the STM32/Hades phases in both
ordinary and focused mode. The trained executable and a second build
from frozen profile `AD34DC51…` both produced `066AA7E5…`.

### Fifth-round interleaved timing

| Fixed phase | Release median s | Round 4 median s | Focused median s | Paired speedup vs release | Paired speedup vs round 4 |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.492 | 0.288 | 0.118 | 4.107× | 2.449× |
| STM32 GND | 0.732 | 0.402 | 0.212 | 3.483× | 1.909× |
| Hades signals | 7.749 | 2.367 | 1.715 | 4.616× | 1.395× |
| Hades GND | 7.209 | 3.322 | 1.752 | 4.158× | 1.833× |

Across six cold-process rounds the median four-phase totals were 16.110,
6.389 and 3.910 s respectively. The median paired speedup was **4.382×
over release** (range 3.736–5.242×) and **1.659× over round 4** (range
1.505–1.732×). Including process startup and I/O gave 4.257× and 1.636×.
The tenfold budget for this comparison was 1.611 s. A diagnostic build
and replay overlapped the beginning of this panel.

In a four-round switch-only comparison on the same executable, enabling
the option reduced the median total from 6.711 to 3.879 s, a paired
1.728× speedup (range 1.676–1.806×). A separate four-round release
confirmation measured 16.722 and 3.640 s, with paired speedups of
4.818 / 5.135 / 4.079 / 4.457×, median **4.637×**. Including process
startup and I/O gave 4.504×. A post-copy smoke run of the published
binary reproduced the STM32 signals hash and its 5,602,051 focused
field-work count.

The opt-in benchmark requires the four board hashes, all routing and
quality outcomes, and every work counter except `field_relaxations`.
To reproduce the comparison in a fresh directory, run

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate r4 build/openpda-route-tenfold-r4.exe `
  --candidate focused build/openpda-route-tenfold-r5.exe --focused-candidate focused `
  --rounds 6 --out-dir build/round5-replay
```

## Tenfold exploration, sixth round (2026-11-28)

The incremental control is `3d508ed` with `--focused-field` and mixed PGO.
In its Hades GND trace, 49 queries fell back to the caller's window and
accounted for 27.19 million field-work units, including their local probes.
Several source sets had over 120,000 cells. A single rectangle around a
widely distributed source could already cover most of the board.

The new focused search groups terminals into 16×16 tiles. Two sweeps
compute the unobstructed octile distance to source and target tile origins.
Each distance is scaled to fine cells and reduced by up to 210 price units
to cover the relative offsets of the endpoints within their tiles.
Ignoring obstacles, entry fees and layer changes gives lower bounds on the
actual path price. The sum of the two bounds at a tile is a lower bound
on every source-to-target path through it.

The trial window encloses all tiles that meet a price budget. It drops
targets whose source-side lower bound exceeds that budget. An omitted
path must end at a dropped target or cross the first tile beyond the
window, including a diagonal corner. The solver compares the local result
with the least bound for either event. Strict inequality certifies the
winner and all its tied alternatives; otherwise the solver widens the
trial or runs the ordinary field. The public numeric-field API and
precomputed successful routes still use their full distance planes.

For full-board requests with at most 1,024 source cells, a bounded walk
can prove that the complete source component contains no target. The full
board has no artificial boundary, so this establishes failure and the
seal verdict directly. Focused mode records zero weighted cells for this
proof. A diagnostic replay checked all 11 such verdicts against independent
weighted fields. Those reference fields settled 26,646,624 cells in Hades
signals and 1,111,902 in STM32 GND.

### Prototype comparisons

All screens used the frozen fifth-round profile and both pinned boards,
with two or three interleaved rounds per candidate. Every screened variant
matched the four reference hashes and all non-timing report fields except
the focused field-work count. The separate panels used their own round-5
controls.

| Candidate | Paired speedup vs round 5 | Decision |
|---|---:|---|
| Two-sided tile bounds / apply only after the old source window | 1.154× / 1.096× | Apply the two-sided bounds directly. |
| Reject individual prepared-queue pops by price plus source bound | 0.994–1.064× | Fewer cells did not compensate for the checks in the expansion loop. |
| 8-cell / 32-cell tiles / layer-dependent via bounds | 1.120× / 1.097× / 1.110× | Retain 16-cell tiles with a shared layer-independent bound. |
| Check the first excluded tile and target / also reuse search buffers | 1.214× / 1.232× | Retain both. |
| Certify all possible descending stale-field continuations during precomputation | 1.168× | Its extra complexity offered little over the 1.152× tile control in that panel. |
| One-dimensional projections / full-board failure proofs / proofs with a wider initial budget | 1.159× / 1.272× / 1.314× | Retain the two-dimensional transform, failure proofs and a starting budget of at least 1,000. |

### Correctness and resource measurements

| Fixed phase | Round 5 focused work | Round 6 focused work | Reduction | KiCad unconnected items |
|---|---:|---:|---:|---:|
| STM32 signals | 5,602,051 | 4,350,500 | 22.3% | 21 |
| STM32 GND | 9,299,851 | 8,039,312 | 13.6% | 4 |
| Hades signals | 94,664,821 | 70,754,241 | 25.3% | 49 |
| Hades GND | 36,189,130 | 16,488,902 | 54.4% | 11 |

Both native Clang test profiles passed. A 550-case weighted-field
differential included dispersed source clusters, clipped windows,
direction and layer restrictions, zero-price vias and overflow. All 500
successful and 50 exhausted cases matched. The checker followed 68,647
optimal cells with 46,499 branching ties. On the two actual boards the
diagnostic repeated the ordinary solver at all 295 successful certificates.
It matched every winning source and all 373,045 visited optimal cells,
including 307,243 branching ties.

In focused mode the four fixed outputs reproduced the pinned SHA-256
values and all non-timing fields apart from `field_relaxations`. The
default mode also preserved that counter. The four phase peaks with the
option were 139.12 / 36.83 / 223.10 / 130.88 MiB. Fixed-input KiCad DRC
matched the unconnected counts and the class sets. Independently refilled
Hades pipelines ended at seven unconnected items in both rounds. Total
findings were 255 and 267, including 52 and 64 inherited PTH-pad shorts.
All other class counts matched. Both focused binaries produced identical
signals and GND outputs from the common refilled input `4CCDC528…`.
The new full pipeline took 15.10 s including KiCad, with router signals
and GND times of 1.47 and 1.10 s. The previous round's separate pipeline
took 26.80 s. Paired fixed-input runs provide the timing comparison.
Local prototype sources, traces and gate outputs are in `build/tenfold-r6`.

All four N32 functional replays passed with the option enabled for 194
router invocations. Their 48 / 32 / 26 / 13 boards matched round 5 byte
for byte. The retained source was trained with Clang 23.1.5,
`-TrainMixed -TrainFocused`, using N32 and the ordinary and focused STM32
and Hades phases. Both the training build and a second build from frozen
profile `10D6262D…` produced executable `CB0BFD3B…`.

### Sixth-round interleaved timing

| Fixed phase | Release median s | Round 5 focused median s | Round 6 focused median s | Paired speedup vs release | Paired speedup vs round 5 |
|---|---:|---:|---:|---:|---:|
| STM32 signals | 0.414 | 0.097 | 0.080 | 5.220× | 1.234× |
| STM32 GND | 0.600 | 0.173 | 0.164 | 3.657× | 1.049× |
| Hades signals | 4.915 | 1.376 | 1.081 | 4.550× | 1.269× |
| Hades GND | 4.343 | 1.434 | 1.085 | 4.007× | 1.329× |

In six rounds the four-phase sums had medians of 10.284, 3.083 and
2.410 s respectively. The paired median was **1.283× over round 5**
(range 1.262–1.287×) and **4.268× over the release** (range 4.193–4.313×).
Including process startup and I/O gave 1.269× and 4.104×. The release
itself ran faster than in the prior day's comparison. In this panel the
round-5 control measured 3.339× over release and the tenfold budget was
1.028 s.

An independent four-round panel compared just the release and round 6.
The median totals were 12.107 and 2.510 s. Paired speedups were 4.102 /
5.041 / 4.605 / 6.317×, median **4.823×**, or 4.641× including process
startup and I/O. Switching the option on and off in the same round-6
executable gave 6.040 s off and 2.876 s on, a paired **2.129×** in four
rounds. All 136 timed outputs passed their hash and report gates. The
published binary also reproduced the STM32 signals output and its
4,350,500 focused field-work count in a post-copy smoke run.

To reproduce the time and board comparisons in a fresh directory, run

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate r5 build/openpda-route-tenfold-r5.exe --focused-candidate r5 `
  --candidate focused build/openpda-route-tenfold-r6.exe --focused-candidate focused `
  --rounds 6 --out-dir build/round6-replay
```

## Tenfold exploration, seventh round (2026-11-28)

The incremental control is `7138186` with its frozen mixed PGO and
`--focused-field`. A trace of its Hades GND phase measured 142.8 ms
preparing the router's source and target lists in 116 calls. For 122
successful window certificates, 692 ms went to numeric solves and a
further 116 ms to constructing and checking trial windows. These times
come from an instrumented run, separate from the timing panels.

### Retained changes

* Source and target cells often arrive in runs on the same grid row. The
  first cell gives a contiguous ID interval in which every valid ID maps
  to the same layer, row and tile. The scan skips further divisions for
  IDs in that interval, including duplicates and reverse-ordered IDs.
  Target runs retain their original positions. The solver copies adjacent
  retained runs together and tests the same exclusion bounds as round six.
* Prune's item comparisons and reach gate depend on copper of the net
  under consideration and on fixed zone membership. When a round accepts
  no edits on that net, the next round can copy its items directly in board
  order. The verbose gate count includes the rejections the skipped scans
  would have repeated.
* Larger nets use the item index for nearby contacts with a one-nanometre
  query margin for the joint tolerance. Per-round boxes cheaply reject
  distant items. Two distinct contacted layers suffice to retain a via.
  Two attached endpoints suffice to retain a segment at least 20 μm long.
  For other segments prune accumulates the extrema of the original
  projections. The pad and island connectivity gates are unchanged.
* After the last routing stage, the current invocation needs grid geometry
  and the zone map for cleanup. It rebuilds the item index on geometry
  changes and skips repainting the occupancy grid. Recursive routing cycles
  construct their own occupancy grids.

### Prototype screens

The two-board screens used the round-6 profile and three or four paired
rounds. Some early screens overlapped prototype compilation. Numbers below
describe those screens; the final comparison uses separately trained
executables and isolated timing runs.

| Candidate family | Median paired speedup vs round 6 | Finding |
|---|---:|---|
| Precomputed focused fields with snapshot replay | 1.024× | The Hades signals trace restored three full fields at uncertain traceback steps. A conservative version that resolved uncertainty before the batch measured 0.945×. |
| A* inside the certified trial with one or four source rectangles | 0.914× / 0.878× | Four rectangles reduced Hades GND work to 8.08 million cells, but computing priorities and preparing rows cost more than the saving. |
| Feasible direct-path price hints and adaptive budgets | 0.974–1.022× | Local witnesses and recent prices did not give a repeatable aggregate advantage. |
| Exclude individual tiles or row strips before expansion | 0.968× / 1.002× | Less work in the queue was offset by constructing and applying the masks. |
| Rotating two-page queue / larger wheel / specialized interior expansion | 0.978× / 0.961× / 1.011× | Retain the existing queue and expansion loop. |
| Bitmap seed lists, interior-seed removal, via-price bound | 0.951–0.981× | Building the extra masks cost more than skipping the redundant seed expansions. |
| Initialize only the cropped rows; track the last dirty band | 1.047× / 0.967× | A checked band view measured 1.017× on its own. Retain the fully initialized distance plane. |
| Skip redundant serial construction of verified precomputed job inputs | 0.994× | The extra provenance checks did not improve the aggregate. |
| Prune contact checks, active nets and projection extrema | 1.067× | Skipping unchanged nets alone gave 1.029×. |
| Prune plus scalar terminal runs / AVX2 range batches / AVX2 plus sparse distance view | 1.082× / 1.087× / 1.089× | Retain the portable scalar runs and prune. The alternatives required SIMD dispatch or different distance storage for little additional throughput. |

### Correctness and resource measurements

Both Clang test profiles passed. An independent 550-field differential
included invalid IDs, duplicated and shuffled terminals, runs across tile
and layer boundaries, direction masks, zero-cost vias and overflow. Round
6 and round 7 agreed across **299,851,200 bytes** of complete distance
planes, work counts and stop prices (SHA-256 `404817EF…`). They matched
all 500 successful and 50 exhausted cases. A second differential ran 144
multi-net prune cases, varying zones, dense contact groups, locked copper,
net selection and cycle counts. The ordered geometry, open counts, prune
counts and emitted prune messages matched byte for byte (`D15A24CF…`).

Default and focused modes reproduced all four pinned boards. The focused
field-work counts remained 4,350,500 / 8,039,312 / 70,754,241 / 16,488,902,
matching round 6. Focused peak working sets were 142.93 / 36.72 / 211.87 /
129.49 MiB against 140.96 / 37.25 / 212.55 / 130.77 MiB in round 6.
KiCad unconnected items remained 21 / 4 / 49 / 11, with the same DRC
classes. Counts of inherited PTH-pad shorts varied on byte-identical boards.

Independent full Hades pipelines both ended at seven unconnected items.
Round 6 and round 7 reported 267 and 239 findings respectively, including
64 and 36 inherited PTH-pad shorts. Every other class count matched.
On the same refilled input `27771809…`, the two focused builds produced
identical signals/GND boards and non-timing reports, including field work.
This full pipeline took 15.78 s including KiCad, with router signals and
GND times of 1.51 and 1.21 s. The previous independent run took 15.10 s.
Local prototypes and raw gate outputs are under `build/tenfold-r7`.

The N32 functional replays ran the focused option on 194 router
invocations. All 48 / 32 / 26 / 13 archived boards matched round 6
byte for byte. The final native sources were retrained with Clang 23.1.5
using `-TrainMixed -TrainFocused`. Both the training build and the second
build from the frozen `9766CE12…` profile produced `1454BC63…`.

### Seventh-round interleaved timing

| Fixed phase | Release median s | Round 6 focused median s | Round 7 focused median s | Paired speedup vs round 6 |
|---|---:|---:|---:|---:|
| STM32 signals | 0.429 | 0.085 | 0.083 | 1.041× |
| STM32 GND | 0.633 | 0.176 | 0.165 | 1.072× |
| Hades signals | 5.654 | 1.114 | 1.074 | 1.029× |
| Hades GND | 5.073 | 1.129 | 0.976 | 1.164× |

Six rounds gave median four-phase sums of 11.763 / 2.501 / 2.288 s.
The median paired ratios were 5.101× over release and 1.097× over round 6.
Hades GND prune took 123 ms in round 6 and 48 ms in round 7. Four separate
rounds gave 5.110× over release. A direct four-round focused comparison
gave 1.087× over round 6. In three default-mode rounds the incremental
gain was 1.020×. The published binary reproduced the pinned STM32 signals
board in a post-copy smoke test.

## Eighth-round applicability and weighted layer costs (2026-11-28)

The incremental control is round 7, commit `ee7045c`, mixed-PGO binary
`1454BC63…`. A source audit found the benchmark board names in runtime
comments. The performance paths dispatch on geometry, grid size, layer
count, masks, prices and the requested backend. Ground-phase selection
still uses the net named `GND`, and the Hades benchmark supplies an explicit
signal-net order on the CLI. The training profile and measured speedups
are specific to the sampled workloads and the reference machine.

As a correctness check, we changed the STM32 filename, board title and
all 51 non-ground net names. After reversing those substitutions, the
signals and chained GND outputs were byte-identical to the originals.
All non-timing report fields also matched, including the focused work
counts, on both round 7 and round 8.

### Weighted CPU search

Round 7's terminal window required unit planar multipliers. Round 8 uses
the least multiplier across physical layers to convert a candidate price
to unit planar distance. For integer prices, dividing by this positive
multiplier and comparing strictly against the omitted-path bound keeps
every equal-price alternative. Vias keep their configured price. The
two- and four-layer prepared-row loop charges each planar edge at the
current layer's rate. Its dominance check compares two paths on that
same layer. The reach-count shortcut bounds a witness using the largest
physical-layer multiplier; excessive prices fall back to numeric search.

The numeric kernel retains its two- or four-layer and unrestricted-mask
conditions. The terminal-window proof can also operate on other supported
layer counts through the general CPU kernel. A zero physical multiplier
supplied through the C++ API disables the positive-price shortcuts. The
CLI accepts multipliers from 1 through 1,000. Diagnostics, GPU capability
checks and the existing scratch-space limits still govern dispatch.

### Validation beyond the timing workloads

* A 420-case differential exercised 60 grids per layer count from two
  through eight. Four grid pitches (40, 75, 127 and 250 μm), varying
  aspect ratios, clipped windows offset from the grid origin, direction and
  layer masks, zero-price vias and overflow were included. There were
  318 positive-weight cases with generated multipliers, 18 with a zero
  multiplier and 84 unit-price cases. Against the general scalar
  solver, every ordinary distance label and work count matched. The two
  binaries' ordinary output streams agreed across 354,640,440 bytes
  (SHA-256 `C116DC90…`). Focused search matched all 379 successful and
  41 exhausted outcomes, including 22,949 optimal cells and 14,330
  branching ties.
* The local `first_mcu_controller.kicad_pcb` fixture was stripped into
  scratch storage for a correctness replay. Its file hash was preserved.
  With two passes and front/back multipliers of 3/2, both builds produced
  the same signals board (`B5D289E2…`) and chained ground board
  (`2EBEF8A3…`). All routing outcomes matched, with 124 and 161 routes
  and zero router-created geometry violations. Focused signals work
  increased from 171.29 to 182.44 million cells; GND work decreased from
  73.48 to 27.26 million. This fixture was used solely for correctness.
* With the usual unit prices, all four pinned boards and every non-timing
  report field matched round 7 in the corresponding mode. With
  `F.Cu=2`, default mode again matched the control's boards and counters.
  Focused mode reproduced the boards and all outcomes, with KiCad
  unconnected counts of 21 / 1 / 34 / 7. DRC class sets and all counts
  outside inherited Hades PTH-pad shorts matched. The four N32 replays
  reproduced all 48 / 32 / 26 / 13 boards from round 7. Both native
  Clang test profiles passed, including GPU parity.
* Independent Hades pipelines at ordinary layer prices both ended at
  seven unconnected items. Total findings were 239 and 267, including
  36 and 64 inherited PTH-pad shorts. Every other class count matched.
  Both binaries routed the same refilled input `972D16A0…` to identical
  phase boards and non-timing reports. The new pipeline took 16.31 s
  including KiCad (router signals/GND 1.62/0.81 s), against 15.78 s in
  round 7's separate pipeline run.

### Matched four-phase timings

Both executables used `--focused-field` and identical prices within each
comparison. Each ground phase started from the control's signals output
for that price policy. The PGO training set included `B.Cu=3`; the two
non-unit price policies in the table were held out from training.

| Price policy | Rounds | Round 7 median total s | Round 8 median total s | Paired speedup |
|---|---:|---:|---:|---:|
| All layers 1 | 5 | 2.235 | 2.282 | 0.988× |
| F.Cu 2, all others 1 | 4 | 9.433 | 3.385 | 2.771× |
| F.Cu 4, B.Cu 2, Hades In1.Cu 5 and In2.Cu 3 | 3 | 7.958 | 3.110 | 2.559× |

With `F.Cu=2`, the four phase speedups in STM32 signals/GND and Hades
signals/GND order were 3.053 / 3.065 / 2.261 / 3.826×. The four paired
total ratios ranged from 2.763 to 2.810×. With ordinary unit prices the
new executable was slower in all five pairs. A separate four-round panel
against the original release measured 4.921× for round 7 and 4.888× for
round 8 at unit prices. Keep the round-7 executable as the standard
research entry point and publish round 8 separately for weighted work.

The frozen-profile screening panel isolated each change with `F.Cu=2`.
The positive-price terminal window alone gave 1.609×, the weighted
prepared-row loop alone 1.337× and both together 2.140×. Adding the
weighted finite-witness proof gave 2.441× in a second screening panel.
The retained executable was then retrained with `-TrainMixed -TrainFocused`
and reproduced from its frozen profile.

With PGO disabled on **both** source revisions, the same Clang AVX2/LTO
build and `F.Cu=2` comparison took 13.480 s on round 7 and 4.051 s on
round 8. Three paired rounds gave **3.331×** (range 3.328–3.368×).
The weighted algorithmic gain thus also appeared without any training
profile. PGO reduced absolute time on both revisions.

Two additional weighted rounds using the repository benchmark command
gave 3.745× over the original release with `F.Cu=2` on both binaries.
Across the final nominal, weighted, mixed, non-PGO and release panels,
184 timed phase outputs matched their policy's control hashes. A
post-copy smoke run of `build/openpda-route-weighted.exe` reproduced
the weighted STM32 signals board and its 7,092,672 field-work count.

The following gate applies the specified layer cost to the baseline
and both candidates and records it in `inputs.json`. Use a fresh output
directory. Local audit data are under `build/tenfold-r8-weighted`.

```powershell
python bench/compare_phases.py --baseline build/openpda-route-release-cd95218.exe `
  --candidate r7 build/openpda-route-tenfold.exe --focused-candidate r7 `
  --candidate weighted build/openpda-route-weighted.exe --focused-candidate weighted `
  --layer-cost F.Cu=2 --rounds 4 --out-dir build/weighted-price-replay
```

### Weighted CPU delivery adoption

The approved round-8 executable from `8d2ba7b` is installed at
`build/openpda-route.exe`, SHA-256 `8BB2CB1C…`. The original tenfold
baseline is archived at `build/openpda-route-release-cd95218.exe`
(`F4531B7D…`). Historical replay commands above use that archive.

After installation, both pinned boards were routed through signals and GND
using default options for the field search and layer prices, then with
`--focused-field --layer-cost F.Cu=2`. All eight outputs matched the
corresponding qualified boards and all non-timing report fields, with zero
router-created violations. OpenPDA's own Python native phase runner also
produced the same STM32 signals and chained GND boards and non-timing
reports as the previous delivery. Adoption logs are local under
`build/adopt-weighted-delivery`.

## Focused CPU default and remaining headroom

Source commit `bc39ae4` makes focused CPU fields the default in the CLI
and `RouteOptions`. The last of `--focused-field` and `--no-focused-field`
wins. Layer prices still default to one. The previous delivery is retained
as `build/openpda-route-weighted.exe`. Training used both CPU modes and
the mixed and weighted workloads. The trained executable and frozen-profile
rebuild produced `892122DD…` from profile `8CF9D665…`.

On both pinned boards, default, explicit on and explicit off were tested for
signals and GND with unit prices and `F.Cu=2`. All 24 outputs and all
non-timing report fields matched the corresponding previous mode. Both flag
orders were checked against their expected work counts. Both native test
profiles passed, including GPU parity. The four N32 suites ran with no field
flag and reproduced all 48 / 32 / 26 / 13 archived boards. The installed
binary was also exercised by OpenPDA's Python phase runner without a field
flag. Its STM32 signals and chained GND boards and counters matched the
previous binary with focused search explicitly enabled.

Fixed-input DRC retained the same unconnected counts and classes.
Independently refilled Hades runs finished with seven unconnected items.
The previous and new runs reported 267 and 275 findings, including 64
and 72 inherited PTH-pad shorts. Every other class count matched. Both
binaries reproduced the same phase boards and non-timing reports when
given the same refilled input `4FD3298F…`.

### Timing and attainable gains

The four-round fixed-input panel recorded median four-phase router totals
of 11.731 s for the original `cd95218` release, 5.262 s with the new mode
disabled and 2.330 s with it enabled. Paired speedup was 5.005× over the
original release and 2.254× over explicit off. In a separate four-round
panel, the same binary with no field flag took 2.324 s and explicit off
took 5.204 s. All 96 timed boards matched the pinned hashes and had their
expected mode-specific work counts.

| Phase, focused mode | Router median s | Pass loop median s | Precomputation inside pass loop, median s |
|---|---:|---:|---:|
| STM32 signals | 0.087 | 0.080 | 0.028 |
| STM32 GND | 0.168 | 0.153 | 0.005 |
| Hades signals | 1.088 | 0.908 | 0.361 |
| Hades GND | 0.986 | 0.881 | 0.069 |

The Hades phases together account for 89% of router wall time. Across
both boards the pass loop accounts for 87%. For each round, let `T` be
the focused total, `P` the sum of pass-loop wall times, and `B` the
original release total. Holding other stages fixed, a twofold improvement
of the whole pass loop would give `B/(T-P+P/2)`, a median **8.85×**
over release. The 10× budget was **1.173 s**. Achieving it solely through
the pass loop would require a median **2.35×** acceleration of that loop.
These are projections. Precompute is already included in passes, and the
field time summed across workers cannot be added to wall time.

The Hades workflow including KiCad took 14.18 s in one separate run. The
five router reports (signals, GND, prune and both close-round phases)
accounted for 3.16 s. The remaining 11.02 s includes external processing,
I/O and startup. Local data and the per-round calculations are in
`build/focused-default-release`.

### Embedded cubin source check

The `bc39ae4` delivery recorded kernel hash `496F6BA6E7A7EDA9` while its
compiled NVRTC string hashed to `7AA2AB071946922D`. On the reference
RTX 4060 Laptop GPU the runtime therefore used NVRTC even for the blob
preference. Recompiling the checked-in CUDA source for `sm_89` reproduced
all 23,520 SASS bytes. Commit `967061b` records the matching hash. The
sync checker now fails on source, hash or requested architecture drift.

Both builds from the existing frozen CPU profile reproduced the same
executable. On clean tracked sources the LTO and diagnostic GPU suites
reported `cubin-blob/sm_89` for the blob run and compared the fields
against the NVRTC and PTX paths. On the two pinned boards, ordinary CPU
routing matched all four previous boards and all non-timing report fields.
Forcing GPU eligibility with `--gpu --gpu-min-area 1` also reproduced all
four pinned hashes, opens and routing outcomes. The GPU work counter
depends on parallel delta-stepping order. Hades signals gave 384,543,424
and 384,585,784 on two runs of the same old binary, and 384,577,190
with the corrected blob selection.

KiCad retained 21 / 4 / 49 / 11 unconnected items, with the same DRC
classes and counts outside the variable inherited Hades PTH-pad shorts.
The four N32 suites reproduced all 48 / 32 / 26 / 13 archived boards.
Local checks are under `build/push-ready-cubin`.
