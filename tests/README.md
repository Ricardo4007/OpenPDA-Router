# Tests

Framework-free executables: each `test_*.cpp` has its own `main`, prints one
line per check and reports through the process exit status (`0` pass, `1`
failure, `2` unavailable, which the runner treats as a skip).  There is no test
framework and no discovery; `build/build_tests_llvm.ps1` compiles the router
sources plus the selected tests and runs them.

## Running

```powershell
pwsh -File build/build_tests_llvm.ps1                  # LTO, every test
pwsh -File build/build_tests_llvm.ps1 -SkipLto         # diagnostic profile
pwsh -File build/build_tests_llvm.ps1 -Only field_gpu  # one test
pwsh -File build/build_tests_llvm.ps1 -NoRun           # build only
```

`-OutDir` selects the object directory (default `build/clang-tests`); the
toolchain parameters from `README.md` apply here too (`-Cpu`, `-ClangRoot`,
`-MsvcRoot`, `-SdkRoot`, `-SdkVersion`, `-BuiltinsLib`, `-ExtraCflags`).
Every run recompiles from scratch: ten translation units are cheap and a stale
object after a header change is not.

Both the LTO and the `-SkipLto` profiles must pass the GPU window parity matrix.

On the tenfold exploration branch, `test_router` also exercises two- and
four-layer fields that exceed the prepared-row threshold. An all-ones mask
forces the same graph through the general loop to compare the entire
distance plane, the early-stop distance and settled-cell count. The index
self-check covers an appended bridge, a foreign net, geometry replacement,
reordering and deletion after the component cache has been populated.

The second-round tests compare the exhaustive weighted repair count against
run-based connectivity with both zero- and positive-price vias, overflow
and directional fallbacks. A dense set of coincident rails exercises the
prune graph's incidence budget. Raster tests compare cached borders with
a direct paint after changing the track width, via diameter and outline.

Third-round regressions compare clipped, one-cell, edge-touching and sealed
window certificates with the numeric field, including outside and blocked
targets. A large initial zero-distance group checks every tentative distance
for via costs 0, 1, 255 and 256.

Fourth-round tests compare the first-via-offer optimization against the
general field on four layers with foreign history fees and equal-price
seeds. The cell-cache self-check also changes layer masks, pad geometry
and grid pitch while comparing every emitted cell with the direct scan.

The focused-field tests check competing via and planar routes, displaced
tile corners, and ties across widely separated sources. They also cover
a clipped search, a full-board source exclusion and an invalid source
that prevents sealing. A default-constructed `RouteOptions` enables the
focused CPU mode. For a CLI regression, compare the default against an
explicit `--focused-field` using identical boards and all counters.
Compare `--no-focused-field` against the previous ordinary-mode results.

The independent-net prune fixture peels a three-link dead end over
successive rounds. It also removes a 15 μm redundant piece whose two
ends lie inside a pad on another net and checks the surviving board order.

The positive-layer-price fixture compares the entire numeric plane to the
general solver, checks a via against a cheaper and a tied planar path, and
exercises the overflow limit in the disconnected-component proof.

## Suites

| file | covers |
|---|---|
| `test_geom.cpp` | geometry, clearance, anchors, rotated and rounded pads |
| `test_kicad.cpp` | KiCad reader and surgical rewriter against a real board |
| `test_raster.cpp` | rasteriser against independent distance oracles |
| `test_field_gpu.cpp` | GPU field against a CPU Dijkstra, every cell; skips without a GPU/NVRTC |
| `test_select.cpp` | exact selector against brute-force enumeration and exact nogood refinement |
| `test_planner.cpp` | coarse planner, obstacle signatures and via portals |
| `test_router.cpp` | router behaviour, fixed-wall reach, shared cut capacity, authorisation and probe budgets on in-memory boards |
| `test_region.cpp` | runtime regions and 45-degree direction masks |
| `test_quality.cpp` | mixed-grid seam costs, equal-cost traceback, ground return corridors, last same-layer outlet and mirrored reuse |

## Local fixtures

Stage 5 uses the local N32 Layout copy at
`tests/n32/N32-Control-RevF/N32-Control.kicad_pcb` for the real-board
`test_kicad` check when it is present. `-Board PATH` can select it
explicitly. The revision directory includes the board, project rules,
schematic and local libraries. The `tests/n32/` tree stays local.

The N32 scripts use `KICAD_HOME` or a detected Windows KiCad installation.
The main and topology replays accept `--kicad-home`; the closeout, memo and
genetic tools accept `--kicad` pointing to `kicad-cli.exe`.
Run the N32 integration gate in a new scratch output directory:

```powershell
python bench/stage5_n32.py --router build/openpda-route.exe --out-dir build/n32-stage5-replay
```

The replay uses Rev F for PB1, SW1, SWCLK and the analogue paths. The two
historical D1 snapshots are in the Rev D fixture directory as
`stage5-d1-before.kicad_pcb` and `stage5-d1-closed-signals.kicad_pcb`.
The script verifies their archived hashes, the Rev F input hash across each
probe, all unselected copper UUIDs and bytes, and KiCad refill, DRC and
schematic parity for the candidate boards. The extended gate also replays the
mixed SWCLK seam, the D1 authorised joint repair and representation-independent
cut diagnosis, crossing swaps, route return overlays, and the ADC3 reuse check.
See [Stage 5](../PLAN_STAGE5.md).

Run the global topology A/B on N32 Rev F and the archived D1 Rev D copy:

~~~powershell
python bench/stage5_topology_n32.py --router build/openpda-route.exe --out-dir build/n32-topology-replay
~~~

This keeps the ordinary routing passes off for both planners. The replay
checks candidate coverage, performs KiCad refill and DRC, and checks repeat
board hashes, topology counters, retained copper and read-only diagnostics.

Replay the closeout bundle on the same N32 project copies:

~~~powershell
python bench/stage5_closeout_n32.py --router build/openpda-route.exe --out-dir build/n32-closeout-replay
~~~

The closeout verifies automatic SWCLK refinement, a real fitted ADC3
template, equal-budget candidate generation, authorised D1 group repair,
and a seeded genetic search with independent KiCad checks.
The genetic replay checks the number of distinct board hashes, the number of
native DRC runs, and the saved report for each repeated output.

Replay the remaining memo checks, including independent refill after
single-object perturbations, ground-via purposes, neighbour-outlet ranking
and the positive and negative genetic path gates:

~~~powershell
python bench/stage5_memo_n32.py --router build/openpda-route.exe --out-dir build/n32-memo-replay
~~~

The fallback real-board fixture for the existing KiCad parser assertions is
`tests/fixtures/first_mcu_controller.kicad_pcb`.  Fixtures are **not tracked**
(`tests/**/*.kicad_pcb` is gitignored).  Without the file the board section
prints `SKIP` and the synthetic parser tests still run.

`test_router` builds its boards in memory and `test_field_gpu` builds its grids
by hand, so the router and GPU suites need no files.  The benchmark boards
under `tests/stm32/` and `tests/hades/` are only used by `bench/` and by the
manual commands in `tests/stm32/README.md`.

## Adding a test

1. add `tests/test_<name>.cpp` with a `main` that returns `0` or `1`;
2. add `<name>` to `$tests` in `build/build_tests_llvm.ps1`;
3. if it needs a new router translation unit, add it to `$core` there and to
   `$defs` in `build/build_llvm.ps1`.
