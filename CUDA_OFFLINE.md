# Offline-compiled CUDA for the MinGW build

> **Historical note (2026-11-19).**  The MinGW build is retired; the supported
> build is Clang 23.1.5 `clang-cl`.  The embedded-cubin mechanism is still used
> by the current binary, but the linking/toolchain notes below describe the
> historical MinGW setup. The current Clang rebuild commands are in
> [the kernel directory](cuda_probe/README.md#rebuild).
>
> **2026-11-23.**  The cubin is rebuilt by `build/build_cubin.ps1`, which
> discovers nvcc/MSVC/SDK and takes `-CudaArch` (default `sm_89`);
> `build/sync_cubin.py --arch <sm_XX>` also writes the arch into
> `kCubinCcMajor`/`kCubinCcMinor` and regenerates the include.  Only `sm_89`
> has ever been executed here: on any other compute capability the router
> ignores the blob and falls back to NVRTC. The current router loads both
> the CUDA driver and NVRTC DLLs at GPU initialization, including when the
> cubin matches. The driver-only measurement below used a separate probe.

Status: **works**. A cubin compiled ahead of time by `nvcc` can be embedded as a
byte array in the single static `openpda-route.exe`, loaded with
`cuModuleLoadData`, and driven through the driver API. Load cost drops from
**11 ms (warm cache) / 73–89 ms (cold cache)** of NVRTC compilation to
**0.02 ms / 0.06 ms**, and the shipped exe no longer needs `nvrtc64_*.dll` or
`nvrtc-builtins64_*.dll` at all.

Everything used to prove this lives in `cuda_probe/` and was built there:

| file | what it is |
| --- | --- |
| `field_kernels.cu` | `fg_prep`, `fg_seed`, `fg_round` copied **verbatim** from `src/field_gpu.cpp` (13 074 chars, byte-identical to the text between `R"CUDA(` and `)CUDA"` — checked with `build/sync_cubin.py --check`) |
| `field_kernels.cubin` | 23 520 B, `-arch=sm_89 -cubin` |
| `field_kernels.ptx` | 23 252 B, `-arch=sm_89 -ptx` |
| `gen_headers.ps1` | turns both into C++ byte arrays |
| `field_cubin.h`, `field_ptx.h` | the generated arrays (`alignas(64)`) |
| `load_cubin.cpp` | the probe: driver init, cubin load, 3 kernels, functional run, timings |
| `load_cubin.exe` | 1 150 045 B, MinGW-built, `-static` |
| `link_test.cpp/.exe` | minimal `-lcuda` link test |
| `probe_run.log`, `probe_run_cold.log` | the runs quoted below |

Nothing under `src`, `include`, `tests` or `build`
was modified.

---

## 1. Compiling the kernels

`nvcc` needs `cl.exe` **and** the MSVC/Windows-SDK include paths even for a
device-only `-cubin` build (its prelude pulls in `cuda_runtime.h` →
`crt/host_config.h` → `crtdefs.h`). The usual `vcvars64.bat` is broken in this
shell, so the environment is set by hand and `--use-local-env` tells nvcc not to
try the batch file itself:

```powershell
$vc  = 'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.51.36231'
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$env:PATH    = "$vc\bin\Hostx64\x64;" + $env:PATH
$env:INCLUDE = "$vc\include;$sdk\Include\10.0.26100.0\ucrt;$sdk\Include\10.0.26100.0\shared;$sdk\Include\10.0.26100.0\um;$sdk\Include\10.0.26100.0\winrt"
$env:LIB     = "$vc\lib\x64;$sdk\Lib\10.0.26100.0\ucrt\x64;$sdk\Lib\10.0.26100.0\um\x64"

nvcc --use-local-env -arch=sm_89 -cubin -o field_kernels.cubin field_kernels.cu
nvcc --use-local-env -arch=sm_89 -ptx   -o field_kernels.ptx   field_kernels.cu
```

Both exit **0**. Output is 4 warnings `C4819` from `cuda_runtime_api.h`
(non-ASCII characters in a CP936 console) — harmless, no diagnostics from our
source.

The three failure modes actually observed, in order, so nobody repeats them:

| attempt | result |
| --- | --- |
| `nvcc -arch=sm_89 -cubin ...` with default PATH | `nvcc fatal : Cannot find compiler 'cl.exe' in PATH`, exit 1 |
| PATH += `...\Hostx64\x64` | `nvcc fatal : Could not set up the environment for Microsoft Visual Studio using '...\vcvars64.bat'`, exit 1 |
| `cmd /c "call vcvars64.bat && nvcc ..."` | vcvars itself dies: `\Microsoft was unexpected at this time` (exit 255) |
| PATH + `INCLUDE`/`LIB` + `--use-local-env` | **exit 0** |

`vcvars64.bat` failing is an environment quirk of this machine (it breaks on the
`(x86)` path), not something the integration depends on; the two env blocks above
are all nvcc needs.

| artifact | size |
| --- | --- |
| `field_kernels.cu` | 11 668 B |
| `field_kernels.cubin` | **19 168 B** |
| `field_kernels.ptx` | **23 252 B** |

For reference, NVRTC compiling the same source for the same arch produces a
cubin of exactly **19 168 B** and PTX of 22 301 B (nvcc's PTX is 951 B bigger;
different optimizer pass ordering, same kernels).

---

## 2. Linking it into a MinGW exe

### `-lcuda` works (with warnings)

```
g++ -std=c++23 -O2 -static -I"D:\ProgramFiles\CUDA\include" -o load_cubin.exe load_cubin.cpp \
    -L"D:\ProgramFiles\CUDA\lib\x64" -lcuda
```

Exit **0**, three warnings `Warning: corrupt .drectve at end of def file` (one
per import-library member GNU ld could not parse), exe 1 150 045 B, and it runs.

The interesting part: `cuda.lib` in CUDA 13.4 is **not** a classic import
library, it is a static shim that resolves the driver itself. `objdump -x` on
the exe shows `pfn_cuInit`, the literal string `nvcuda.dll`, and **no
`DLL Name: nvcuda.dll` import descriptor** — i.e. the shim does
`LoadLibrary("nvcuda.dll")` + `GetProcAddress` internally. That is why a
MinGW/GNU-ld link against an MSVC-format `.lib` succeeds here at all.

Cost: the shim is big. An empty `-static` exe is 60 509 B; a `-static` exe that
merely calls `cuInit` through `-lcuda` is **534 586 B** → **≈ +474 KB**.

### `LoadLibraryA` + `GetProcAddress` also works, and is what I recommend

`load_cubin.cpp::getproc_test()` does exactly what `field_gpu.cpp` does today —
`LoadLibraryA("nvcuda.dll")`, then `GetProcAddress` for `cuInit`, `cuDeviceGet`,
`cuDevicePrimaryCtxRetain`, `cuCtxSetCurrent`, `cuModuleLoadData`,
`cuModuleGetFunction`, `cuMemAlloc_v2`, `cuMemcpyHtoD_v2`, `cuMemcpyDtoH_v2`,
`cuMemsetD32_v2`, `cuLaunchKernel`, `cuCtxSynchronize` — loads the *embedded*
cubin and runs `fg_seed`:

```
recommended path: LoadLibraryA(nvcuda.dll) + GetProcAddress, no cuda.lib
  dist[0]=0 dist[5]=0 dist[9]=0, others INF=1, cubin load 0.060 ms
  [ok] GetProcAddress path: fg_seed sets dist[seed]=0 for {0,5,9}
```

**So: no link change is needed at all.** That is the best outcome for the
project — the exe stays MinGW-built and self-contained, and the only new bytes
are the 19 KB cubin.

Embedding cost, measured: `-static` exe 60 509 B → **79 518 B** with the cubin
array referenced (+19 009 B, i.e. the cubin itself; it fits the section padding).

---

## 3. Functional proof

Full pipeline `fg_prep` → `fg_seed` → `fg_round` until `ctl[5]`, on a synthetic
32×32 = 1024-cell free grid, all nine edge kinds live, then **every** cell
compared against a host Dijkstra over the same graph (10 orthogonal, 14
diagonal) instead of a hand-computed constant:

```
functional: fg_prep + fg_seed + fg_round on 32x32, seeds {0,5,9}, delta=32
  [ok] after fg_seed: dist[0] == 0 (got 0)
  [ok] after fg_seed: dist[5] == 0 (got 0)
  [ok] after fg_seed: dist[9] == 0 (got 0)
  [ok] after fg_seed: dist[1] still INF (got 0xffffffff)
  rounds to fixpoint: 40 (levels=12 relaxations=1099)
  [ok] all 1024 layer-0 cells equal host Dijkstra (mismatches 0; ...)
  dist[(1,0)] = 10 (host 10)
  dist[(0,1)] = 10 (host 10)
  dist[(1,1)] = 14 (host 14)
  dist[(31,31)] = 398 (host 398)
...
PASS
```

`delta` is a CLI argument (`load_cubin.exe <reps> <delta>`). **`delta=32` matters**:
it makes the true distances span 12 buckets, so the *loose*-list promotion path
(`ctl[2]`, `ctl[3]`, the `inl`/`tag` dance and the last-block handshake across
40 rounds) is actually executed. `delta=1024` finishes in one bucket and never
touches it. Both give 0/1024 mismatches; `delta=64` gives `levels=6`, also 0.

Note on a wrong expectation I had first: with seeds {0,5,9} the far corner is
398 (= 22·14 + 9·10 from seed 9), not 434 (= 31·14 from seed 0). The kernel was
right; the reference was seeding only one cell.

`CUDA_PROBE_NO_NVRTC=1 ./load_cubin.exe 10` also passes — with NVRTC never
loaded, which is the whole point.

---

## 4. Load time: cubin vs NVRTC

RTX 4060 Laptop, 24 SMs, sm_89, driver API 13040, CUDA 13.4. 20–30 fresh
`cuModuleLoadData` + `cuModuleUnload` pairs per row, milliseconds:

| path | first | median | best |
| --- | --- | --- | --- |
| **cubin**, cache irrelevant | **0.056** | **0.021** | 0.019 |
| PTX, driver JIT, `CUDA_CACHE_DISABLE=1` | 30.197 | 27.346 | 26.940 |
| PTX, driver JIT, warm ComputeCache | 0.229 | 0.074 | 0.072 |
| **NVRTC** create+compile+getCUBIN, `CUDA_CACHE_DISABLE=1` | **89.111** | **73.061** | 69.499 |
| NVRTC, warm disk cache | 22.0 | 11.0 | 9.95 |

So, in a fresh process:

* offline cubin: **~0.06 ms** (0.02 ms for any later module load);
* NVRTC with a warm cache: **~11 ms** steady, 22 ms for the first compile;
* NVRTC on a cold cache (first ever run on the machine, or after a driver
  update): **~73–89 ms**;
* PTX JIT is not a cheap fallback either: **27 ms** cold — but ~0.07 ms warm,
  because the driver keeps a disk JIT cache.

**≈ 500× faster than warm NVRTC, ≈ 1500–4000× faster than cold NVRTC**, and it
also removes the first-run-on-a-new-machine outlier entirely.

### In situ, in the real binary

```
openpda-route.exe --board experiments\first_mcu_controller\kicad\first_mcu_controller.kicad_pcb
                  --output cuda_probe\tmp_out.kicad_pcb --phase signals --gpu --verbose
gpu: available=1 (NVRTC 13.4, "NVIDIA GeForce RTX 4060 Laptop GPU" sm_89, 24 SMs cubin/sm_89,
    delta=1024, 96x256 threads, 9 edge stages, 4 device work lists)
```

The router prints *which* path it took but not how long initialisation took, so
I measured the process-level effect on a small board
(`routing\import_test.kicad_pcb`, `--time-budget 2`, two runs each):

| | run 1 | run 2 |
| --- | --- | --- |
| `--gpu` | 2245.8 ms | 2280.8 ms |
| `--no-gpu` | 2132.9 ms | 2140.5 ms |

≈ **+113…140 ms per process** for the GPU path on a board whose fields are too
small to pay it back. That is dominated by the NVRTC startup (73–89 ms cold,
22 ms warm, on top of CUDA context creation), and it is exactly the term the
embedded cubin removes.

---

## 5. Recommended integration into `field_gpu.cpp`

No code in `src` was touched; this is the plan.

### 5.1 One source, two consumers

`kKernelSource` stays the single source of truth. Add a dev-time generator
(`tools/gen_field_cubin.py`, run manually or from CI, **not** part of the normal
build) that:

1. extracts the text between `R"CUDA(` and `)CUDA"` from `src/field_gpu.cpp`;
2. asserts it is byte-identical to `cuda_probe/field_kernels.cu` (drift guard —
   this is the check that keeps the embedded SASS honest);
3. runs the two `nvcc` commands from §1;
4. writes `src/field_kernel_blob.inc` containing
   `alignas(64) static const unsigned char kFieldCubinSm89[]` + `...Size`, and
   `kFieldPtxCompute89[]` + `...Size`, with the nvcc version, source SHA-256 and
   compile date in a comment.

Ship the `.inc`, not the `.cu`: one TU, no build-system change, no link change.

### 5.2 `build_kernel()` — replace the two-attempt loop with a three-tier chain

Today it tries NVRTC→cubin then NVRTC→PTX. New order:

```cpp
static bool embedded_cubin(unsigned maj, unsigned min, const unsigned char** img, size_t* len);
// (8,9) -> kFieldCubinSm89.  Add more pairs later; ~19 KB each.

bool build_kernel(Session& s, std::string& why) {
  const unsigned char* img; size_t len;
  // 1. exact SASS for this device: no compiler, no DLLs, ~0.02 ms
  if (embedded_cubin(s.ccMajor, s.ccMinor, &img, &len)) {
    if (s.drv.moduleLoadDataEx(&s.mod, img, 0, nullptr, nullptr) == kCuSuccess) {
      if (get_three(s)) { s.desc += " offline-cubin/sm_XX"; return true; }
      s.drv.moduleUnload(s.mod); s.mod = nullptr;   // do NOT set s.broken
    }
    // fall through: an older driver may still reject the SASS
  }
  // 2. embedded compute_89 PTX: the driver JITs it, still no nvrtc
  if (s.ccMajor * 10 + s.ccMinor >= 89 &&
      s.drv.moduleLoadDataEx(&s.mod, kFieldPtxCompute89, 0, nullptr, nullptr) == kCuSuccess) {
    if (get_three(s)) { s.desc += " offline-ptx/compute_89"; return true; }
    s.drv.moduleUnload(s.mod); s.mod = nullptr;
  }
  // 3. today's NVRTC path, verbatim, only as a last resort
  ...
}
```

Key detail: a failed embedded load must **not** set `s.broken` (today only the
NVRTC failure path does, via `fail()`), otherwise one rejected cubin would
permanently disable the GPU for the process.

### 5.3 `init_locked()` — make NVRTC lazy

Split it at `streamCreate`:

* `init_driver(s)` — everything up to and including `cuStreamCreate` (unchanged);
* `load_kernels(s)` — the chain above;
* `load_nvrtc(s)` — the current `LoadLibraryA(kNvrtcNames/paths)` block,
  `preload_builtins(dir_of(s.hNvrtc))`, the `NvrtcApi` `GetProcAddress` block and
  the "missing symbol" check, **called only from tier 3**.

`init_locked()` becomes `init_driver(s) && load_kernels(s)`. Consequences:

* `nvrtc64_{130,133,134}_0.dll` and `nvrtc-builtins64_*.dll` are no longer
  required on the target machine — only `nvcuda.dll`, which the driver installs
  into System32;
* `preload_builtins()` (a workaround for CUDA's bin dir not being on PATH) only
  runs in the fallback, and can be dropped entirely if the offline tiers are
  considered sufficient — that also removes `dir_of()`'s only caller;
* `kNvrtcNames/kNvrtcPaths/kBuiltinNames` stay for the fallback.

### 5.4 `gpu_description()`

Append `s.desc`'s new tier tag (already done by the `s.desc += ...` above), so
`--verbose` distinguishes `offline-cubin/sm_89`, `offline-ptx/compute_89` and
`nvrtc cubin/sm_89` at a glance. Keep the existing wording otherwise — the
`FieldStats`/report JSON schema should not change.

### 5.5 `compute_field_gpu()`

**No change.** Same three `CUfunction` handles, same launches, same buffers.
The only observable difference is that `init_locked()` returns ~11–89 ms earlier
the first time.

### 5.6 Multi-arch later

Each extra arch is one more `-arch=sm_XX -cubin` in the generator and one more
case in `embedded_cubin()`. Four archs ≈ 77 KB of `.rdata` — still 6× cheaper
than the 474 KB `-lcuda` shim, and it removes a runtime dependency. Do **not**
link `-lcuda` (§2): it works, but it buys nothing here.

---

## 6. Unverified / risks

* Only **sm_89** was compiled and run. The PTX and NVRTC fallbacks are designed
  but not executed, because this machine has no other GPU.
* The **router itself was not rebuilt** with an embedded cubin (constraint: no
  edits under `src`). The probe reproduces the loader path and the kernel
  numerics, not a real board's routing run.
* The synthetic grid is single-layer with `allow_via=0`, so the **via edge
  (`e == 8`) and the `viaflag`/`cellcost` layer-1 addressing were not
  exercised**. Covered by the existing `test_field_gpu` on CPU/GPU comparison,
  not by this probe.
* Work-list overflow (`ctl[9]`) was never triggered; the `cap = 2N + 4096`
  sizing assumption is untested here.
* A cubin is tied to the toolkit that produced it. If the target driver is older
  than that CUDA version, `cuModuleLoadData` can fail with
  `CUDA_ERROR_NO_BINARY_FOR_GPU`/`UNSUPPORTED_PTX_VERSION`; tier 2 (embedded
  compute_89 PTX) exists for that, at +23 KB. Record the generating toolkit
  version in the generated header (5.1).
* The generator must be re-run whenever `kKernelSource` changes. The drift guard
  in 5.1 is what prevents shipping SASS that no longer matches the NVRTC text —
  without that test this scheme silently rots.
