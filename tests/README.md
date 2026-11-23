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

Both the LTO and the `-SkipLto` profiles must be green.  `-SkipLto` is the
diagnostic build that exposes the GPU window parity issue (see
`PERF_BACKLOG.md` E0).

## Suites

| file | covers |
|---|---|
| `test_geom.cpp` | geometry, clearance, anchors, rotated and rounded pads |
| `test_kicad.cpp` | KiCad reader and surgical rewriter against a real board |
| `test_raster.cpp` | rasteriser against independent distance oracles |
| `test_field_gpu.cpp` | GPU field against a CPU Dijkstra, every cell; skips without a GPU/NVRTC |
| `test_select.cpp` | exact selector against brute-force enumeration |
| `test_planner.cpp` | coarse planner properties |
| `test_router.cpp` | router behaviour on in-memory boards |
| `test_region.cpp` | runtime regions and 45-degree direction masks |

## Local fixtures

`test_kicad` needs a real board for its byte-for-byte rewrite check:
`tests/fixtures/first_mcu_controller.kicad_pcb`.  Fixtures are **not tracked**
(`tests/**/*.kicad_pcb` is gitignored).  Without the file the board section
prints `SKIP` and the test exits 0; pass a board as the first argument to run
it against another copy, although the pinned assertions expect the documented
fixture.

`test_router` builds its boards in memory and `test_field_gpu` builds its grids
by hand, so the router and GPU suites need no files.  The benchmark boards
under `tests/stm32/` and `tests/hades/` are only used by `bench/` and by the
manual commands in `tests/stm32/README.md`.

## Adding a test

1. add `tests/test_<name>.cpp` with a `main` that returns `0` or `1`;
2. add `<name>` to `$tests` in `build/build_tests_llvm.ps1`;
3. if it needs a new router translation unit, add it to `$core` there and to
   `$defs` in `build/build_llvm.ps1`.
