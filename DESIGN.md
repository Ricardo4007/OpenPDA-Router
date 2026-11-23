# OpenPDA-Router - C++ autorouter

Replacement for `tools/finish_routing.py` (and the FreeRouting step it finishes),
driven by the measurements in the original OpenPDA Python-router efficiency study
and the literature survey in its §8.

## Why this shape

The measured bottleneck was **not** the cost function: 79 % of wall clock went to
re-solving the same connection after a rollback that discarded the result, and the
remaining cost was CPython at 13–17 µs per A\* node. The survey's convergent finding
was that the frontier is the *search space* and *state management*, not heuristics:

| Decision | Evidence |
|---|---|
| No `connect()` recursion. Pass-based loop; a ripped net waits for the next pass. | FreeRouting 2.0.1: "waits for the next pass … keeps two nets from ripping each other up in a circle" |
| Scored incumbent + snapshot restore instead of replaying an attempt. | KiCad `NODE::Branch()` copy-on-write; FreeRouting keeps 30 scored snapshots |
| Do-not-rip relations (A ripped B twice ⇒ B may not rip A). | FreeRouting `RipupMemory`; the only mechanism that makes a pairwise contest terminate *structurally* |
| Tri-state search result (`found` / `exhausted` / `capped`). | `exhausted` is a proof of unreachability and must not be retried |
| History cost charged on the **blocking frontier**, monotone, capped. | PathFinder `h(n)`; our old router charged the discarded whole path |
| Exact cost-to-go field instead of A\* per connection. | VLSI "guide" lever; on 2×1.17 M cells the field is cheaper than the frontier it replaces |
| Delta-stepping on the GPU. | GAMER (TCAD 2023) 19.85× on the coarse stage; here the field is embarrassingly parallel |
| Flat arrays, integer nanometres, radix heap / bucket queue. | 2.80 µs/node is reachable in CPython; C++ should be ~100× below our old figure |

Rejected on evidence: JPS/JPS+ (`hist` destroys the uniform-cost precondition),
PathFinder's `p(n)` (capacity-1 grid degenerates to "no overuse"), a topological
rewrite (removes 3 % of our cost, not 79 %), and calling KiCad's PNS (not
scriptable: welded to `PCB_EDIT_FRAME`, no SWIG binding, `run_action` unstable).

## Numerics

* Coordinates are `int64_t` nanometres. KiCad's mm text → nm is exact (4 decimals).
* Raster 0.05 mm default; costs are integers in "tenths of a cell" (10 / 14 / 150).
* The raster is a **filter**; legality is decided by exact geometry at commit time
  (`geom::clearance`), exactly as the Python router did. The raster may only ever
  be pessimistic — `RASTER_MARGIN` covers the chord sag between adjacent centres.

## Layout

```
include/openpda/core.hpp    types, Item, Board, Rules            (frozen contract)
include/openpda/geom.hpp    exact distances, touches, violations
include/openpda/kicad.hpp   parse .kicad_pcb, surgical rewrite
include/openpda/raster.hpp  occupancy / fixed / via-ok grids
include/openpda/field.hpp   exact cost-to-go, CPU and GPU
include/openpda/router.hpp  pass loop, stats
src/                        implementations
tests/                      one executable per module, run with ctest
```

## CUDA / kernel loading

The runtime path never uses `nvcc`: the kernels live as CUDA C source strings,
are compiled at startup by **NVRTC** (`nvrtc64_*_0.dll`) and loaded through the
**driver API** (`nvcuda.dll`) with `LoadLibrary` / `GetProcAddress`.  No import
library, no host compiler, and a clean CPU fallback when either DLL or the device
is missing.

For the faster path, a prebuilt cubin is embedded in `field_cubin.inc`.  It is
produced offline by `build/build_cubin.bat` (nvcc + the MSVC environment),
then `build/embed_cubin.py` re-embeds it; `sync_cubin.py` keeps the
embedded source hash in sync.  The two paths must agree, which
`test_field_gpu` checks.

## Build

```powershell
# Release build (PGO + LTO), the supported compiler is Clang 23.1.5:
pwsh -File build/build_llvm.ps1 -Out build/openpda-route.exe
# Fast screening build without PGO:
pwsh -File build/build_llvm.ps1 -SkipPgo -Out build/openpda-route-dev.exe
# Tests, LTO and no-LTO diagnostic:
pwsh -File build/build_tests_llvm.ps1
pwsh -File build/build_tests_llvm.ps1 -SkipLto
```

The GCC/MinGW CMake build that this section used to describe was retired in
2026-11; see `PERF_BACKLOG.md` E5.  The build scripts and the delivery/profile
manifest are the supported entry points.
