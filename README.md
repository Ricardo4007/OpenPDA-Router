# OpenPDA-Router

C++ autorouter split out of the OpenPDA project.  It reads and writes KiCad
`.kicad_pcb` files and is consumed by the sibling OpenPDA Python pipeline when
`build/openpda-route.exe` exists.  Clang is the only supported compiler.

## Layout

- `src/`, `include/openpda/` -- router sources (raster, field search, router,
  KiCad reader/writer, planner, zones, regions).
- `tests/` -- framework-free test executables (`test_*.cpp`) plus the pinned
  STM32/Hades benchmark fixtures under `tests/stm32/` and `tests/hades/`.
- `bench/` -- measurement and board-preparation drivers; `perf_bench.py` is the
  two-board entry.
- `build/` -- the durable build/tooling scripts plus local output.  The
  directory contents are gitignored except the scripts; delivery binaries are
  not published.
- `profiles/` -- the frozen PGO profile for the current delivery.
- `cuda_probe/` -- offline kernel source and header-generation helper.  The
  generated cubin/PTX headers are gitignored and rebuilt by
  `build/build_cubin.bat`.
- `experiments/` -- local comparison outputs (gitignored).
- `.gitattributes` -- byte policy: every file that participates in a pinned
  SHA-256 (router sources, the KiCad fixtures, the frozen profile) is `-text`,
  so a clone cannot rewrite its line endings and the `ARTIFACTS.md`/`tests/*`
  hashes stay reproducible.

## Build and test

```powershell
# Delivery: Clang 23.1.5, /O2 /arch:AVX2 /MT -flto + PGO
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-clean.profdata `
    -Out build/openpda-route.exe

# Fast screening build (no PGO)
pwsh -File build/build_llvm.ps1 -SkipPgo -Out build/openpda-route-dev.exe

# Tests: LTO by default, -SkipLto for the diagnostic profile
pwsh -File build/build_tests_llvm.ps1
pwsh -File build/build_tests_llvm.ps1 -SkipLto
```

A retrain produces a different profile and therefore a different binary layout;
freeze the profile and record both SHA-256 values in `ARTIFACTS.md`.  Two builds
from the same frozen profile are byte-identical (`/Brepro`).

## Quality and measurements

- Exact changes must reproduce the four pinned board hashes and all counters;
  see `PERF_BACKLOG.md` and `PERF_TUNING_LOG.md`.
- Performance decisions use only `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`
  and `tests/hades/HadesMicro/HadesMicro.kicad_pcb`.
- Current state and numbers: `STATE.md`; delivery/profile hashes:
  `ARTIFACTS.md`; CLI reference: `CLI.md`; known defects: `BUG_AUDIT.md`.
- GCC/CMake builds, the GCC PGO scripts and the C++26/GCC probes were retired;
  do not reintroduce them.

## Relationship to OpenPDA

This project has no build-time dependency on OpenPDA.  The optional consumer is
`../OpenPDA/src/openpda/design_agent/pcb_pipeline.py`, which looks for
`../OpenPDA-Router/build/openpda-route.exe` (override with
`OPENPDA_ROUTER_PROJECT`).  The Python router and its integration benchmarks
remain in OpenPDA.
