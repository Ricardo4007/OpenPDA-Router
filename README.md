# OpenPDA-Router

C++ autorouter split out of the OpenPDA project.  It reads and writes KiCad
`.kicad_pcb` files and is consumed by the sibling OpenPDA Python pipeline when
`build/openpda-route.exe` exists.  Clang is the only supported compiler.

## Layout

- `src/`, `include/openpda/` -- router sources (raster, field search, router,
  KiCad reader/writer, planner, zones, regions).
- `tests/` -- framework-free test executables (`test_*.cpp`); see
  `tests/README.md`.  The pinned STM32/Hades benchmark boards are local inputs
  and are **not** tracked; put copies under `tests/stm32/` and `tests/hades/`
  to run the board-dependent checks.
- `bench/` -- measurement and board-preparation drivers; `perf_bench.py` is the
  two-board entry.
- `build/` -- the durable build/tooling scripts plus local output.  The
  directory contents are gitignored except the scripts; delivery binaries are
  not published.
- `profiles/` -- the frozen PGO profile for the current delivery (local only,
  not tracked: a profile is tied to the toolchain and the training run).
- `cuda_probe/` -- the offline kernel source (`field_kernels.cu`) and the
  legacy header generator.  Generated cubins/headers are gitignored; the blob
  the router actually embeds is the tracked `src/field_cubin.inc`, rebuilt by
  `build/build_cubin.ps1` + `build/sync_cubin.py` (see `cuda_probe/README.md`).
- `experiments/` -- local comparison outputs (gitignored).
- `.gitattributes` -- byte policy: every hash-pinned file is `-text` (router
  sources, plus the KiCad fixture/profile patterns for local copies), so its
  bytes survive a clone on any platform.

## Prerequisites

The reference configuration; the parameters below retarget every install path.

- Windows 10/11 x64 and PowerShell 7 (`pwsh`).
- LLVM/Clang 23.1.5: `clang-cl`, `lld-link`, `llvm-profdata` and
  `clang_rt.builtins-x86_64.lib`.
- Visual Studio BuildTools with the C++ workload (MSVC 14.51 reference) and a
  Windows 10/11 SDK (10.0.26100.0 reference).
- Python 3 for the `bench/` scripts, `build/sync_cubin.py` and the PGO training
  inside `build_llvm.ps1`.
- Optional: KiCad 10 (`kicad-cli`) for DRC numbers; a CUDA toolkit plus an
  NVIDIA GPU for `--gpu`; nvcc + MSVC only when rebuilding the embedded cubin.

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
from the same frozen profile are byte-identical (`/Brepro`).  `profiles/` is
gitignored: a clone can train and freeze its own profile, but the published
binary hash is only reproducible with the same profile and toolchain.

## Quick start

```powershell
pwsh -File build/build_llvm.ps1 -SkipPgo -Out build/openpda-route-dev.exe

build\openpda-route-dev.exe --board in.kicad_pcb --output out.kicad_pcb `
    --phase signals --report out.json
```

Exit status is `0` written, `1` fatal, `2` usage, `3` refused (the final exact
check found router-created violations; the report is still written).  Every
flag, the report JSON and the compatibility notes are in `CLI.md`.

## Build parameters

Nothing below is required on the reference machine: the defaults are the pinned
toolchain.  Use it on machines with a different install layout, CPU or GPU.
Priority per setting: script parameter, environment variable, `PATH`, reference
install location (see `build/toolchain.ps1`).

| setting | script parameter | environment |
|---|---|---|
| LLVM install | `-ClangRoot` | `OPENPDA_LLVM_ROOT` |
| compiler builtins | `-BuiltinsLib` | `OPENPDA_BUILTINS_LIB` |
| MSVC tools | `-MsvcRoot` | `OPENPDA_MSVC_ROOT` |
| Windows SDK | `-SdkRoot`, `-SdkVersion` | `OPENPDA_WINSDK_ROOT`, `OPENPDA_WINSDK_VER` |
| CPU baseline | `-Cpu` | `OPENPDA_CPU` |
| CUDA toolkit (cubin only) | `-CudaRoot` | `OPENPDA_CUDA_ROOT` / `CUDA_PATH` |
| cubin target (cubin only) | `-CudaArch` | `OPENPDA_CUDA_ARCH` |
| extra compiler flags | `-ExtraCflags` | -- |

`-Cpu` accepts:

| value | flag | runs on |
|---|---|---|
| `avx2` (default) | `/arch:AVX2` | Haswell and newer.  The reference build; only this configuration has pinned hashes and performance numbers. |
| `baseline` | none (x64 = SSE2) | every x86-64 CPU; use it when the target may lack AVX2 |
| `avx` | `/arch:AVX` | Sandy Bridge and newer |
| `avx512`, `avx512f` | `/arch:AVX512[F]` | Skylake-SP and newer |
| `native` | `-march=native` | this exact machine; not reproducible |

Anything of the form `/arch:...` or `-march=...` is passed through unchanged.
A binary built for a higher baseline executes those instructions
unconditionally (there is no runtime dispatch), so it dies with an illegal
instruction on an older CPU; `baseline` is the widest-compatibility build.

The code contains no AVX-512 intrinsics, so `-Cpu avx512` only changes
auto-vectorization.  It is **untested**: correctness, speed and the pinned
hashes were never measured for it, and AVX-512 downclocks some parts, so do not
treat it as a faster delivery without re-running the test suite and the
two-board benchmark.

### GPU / CUDA

Compiling the router does not need CUDA.  The shipped SASS blob is built for one
compute capability (`kCubinCcMajor`/`kCubinCcMinor` in `src/field_gpu.cpp`,
default `8.9`) and is the only path that needs no CUDA DLL at runtime.  On any
other GPU the router falls back to NVRTC compiling the same kernel text, which
needs a driver (`nvcuda.dll`) plus `nvrtc64_*.dll` and
`nvrtc-builtins64_*.dll` from a CUDA toolkit on the target machine, and costs
~10-90 ms on the first run.  `OPENPDA_GPU_KERNEL=blob|nvrtc|ptx` forces a path
for A/B checks.

To retarget the blob for another GPU family, rebuild it with the toolkit and
write the matching constants and header in one step:

```powershell
pwsh -File build/build_cubin.ps1 -CudaArch sm_86   # nvcc + MSVC, no C++ rebuild
python build/sync_cubin.py --arch sm_86            # cubin + kCubinCc* + inc
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-clean.profdata `
    -Out build/openpda-route.exe
```

Without CUDA/CUDA-enabled GPU the `-SkipPgo` build and the whole test suite
still work; only `--gpu` at runtime is affected.

## Quality and measurements

- Exact changes must reproduce the four pinned board hashes and all counters on
  the local board copies; see `PERF_BACKLOG.md` and `PERF_TUNING_LOG.md`.
- Performance decisions use only `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`
  and `tests/hades/HadesMicro/HadesMicro.kicad_pcb` (both local-only).
- GCC/CMake builds, the GCC PGO scripts and the C++26/GCC probes were retired;
  do not reintroduce them.

## Documentation map

| file | contents |
|---|---|
| `CLI.md` | every flag, exit codes and the report JSON |
| `DESIGN.md` | architecture and data flow |
| `RESEARCH_ALGORITHMS.md` | algorithm choices and their sources |
| `STATE.md` | current state and measured numbers |
| `ARTIFACTS.md` | delivery binary/profile provenance and hashes |
| `BUG_AUDIT.md` | fixed and known-open defects |
| `PERF_BACKLOG.md` | performance workstreams and acceptance rules |
| `PERF_TUNING_LOG.md` | per-change A/B evidence and decisions |
| `GOAL.md`, `PLAN_GLOBAL.md` | goals and the global plan |
| `RESULTS.md`, `RESULTS_SESSION.md` | measurement sessions |
| `CUDA_OFFLINE.md` | offline cubin mechanism and load-time measurements |
| `AGENTS.md` | rules for coding agents |
| `bench/README.md` | benchmark harness and measurement rules |
| `tests/README.md` | test suite, fixtures, adding a test |
| `tests/stm32/README.md` | pinned STM32 board (local input) |
| `tests/fixtures/README.md` | parser fixture (local input) |
| `cuda_probe/README.md` | offline kernel source and cubin rebuild |

## Relationship to OpenPDA

This project has no build-time dependency on OpenPDA.  The optional consumer is
`../OpenPDA/src/openpda/design_agent/pcb_pipeline.py`, which looks for
`../OpenPDA-Router/build/openpda-route.exe` (override with
`OPENPDA_ROUTER_PROJECT`).  The Python router and its integration benchmarks
remain in OpenPDA.

## License

MIT -- see `LICENSE`.  Everything tracked here is original work: sources,
tests, benchmark harness and documentation.  The benchmark boards and the
frozen PGO profile are local inputs and are not distributed with the
repository.
