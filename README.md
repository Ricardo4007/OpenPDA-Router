# OpenPDA-Router

C++ autorouter split out of the OpenPDA project.  It reads and writes KiCad
`.kicad_pcb` files and is consumed by the sibling OpenPDA Python pipeline when
`build/openpda-route.exe` exists.  Clang is the only supported compiler.

## Layout

- `src/`, `include/openpda/` -- router sources (raster, field search, router,
  KiCad reader/writer, planner, zones, regions).
- `tests/` -- framework-free test executables (`test_*.cpp`).  The pinned
  STM32/Hades benchmark boards are local inputs and are **not** tracked; place
  copies under `tests/stm32/` and `tests/hades/` when you want to run the
  board-dependent checks (see those directories' READMEs).
- `bench/` -- measurement and board-preparation drivers; `perf_bench.py` is the
  two-board entry.
- `build/` -- the durable build/tooling scripts plus local output.  The
  directory contents are gitignored except the scripts; delivery binaries are
  not published.
- `profiles/` -- the frozen PGO profile for the current delivery (local only,
  not tracked: a profile is tied to the toolchain and the training run).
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
from the same frozen profile are byte-identical (`/Brepro`).  `profiles/` is
gitignored: a clone can train and freeze its own profile, but the published
binary hash is only reproducible with the same profile and toolchain.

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

## License

MIT -- see `LICENSE`.  Everything tracked here is original work: sources,
tests, benchmark harness and documentation.  The benchmark boards and the
frozen PGO profile are local inputs and are not distributed with the
repository.
