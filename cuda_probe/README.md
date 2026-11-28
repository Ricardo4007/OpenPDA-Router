# cuda_probe

The offline CUDA kernel source and the legacy header generator.  Nothing here
is compiled by the normal build.

| file | role |
|---|---|
| `field_kernels.cu` | the kernel text (`fg_prep`, `fg_seed`, `fg_round`); must stay byte-identical to the `R"CUDA(...)CUDA"` string in `src/field_gpu.cpp` |
| `gen_headers.ps1` | legacy emitter that turns `field_kernels.cubin` / `.ptx` into byte-array headers |
| `field_kernels.cubin`, `field_kernels.ptx`, `field_cubin.h`, `field_ptx.h` | generated and gitignored |

The router embeds `src/field_cubin.inc` (tracked), not these files.
`build/sync_cubin.py` regenerates the include from `field_kernels.cubin` and
keeps the kernel string, `kCubinSourceHash` and the compute-capability
constants in `src/field_gpu.cpp` in sync.  At runtime the blob is used only
when the source hash and device compute capability match. The GPU backend
loads the driver and NVRTC DLLs at initialization. A matching cubin saves
the runtime compilation step.

## Rebuild

For the reference GPU (compute 8.9) and a consistency check:

```powershell
python build/sync_cubin.py --arch sm_89
python build/sync_cubin.py --check
```

For another GPU family, rebuild, embed and check the requested target:

```powershell
python build/sync_cubin.py --arch sm_86
python build/sync_cubin.py --check --arch sm_86
```

`build_cubin.ps1` needs nvcc and the MSVC/SDK paths; `-CudaRoot`,
`-MsvcRoot`, `-SdkRoot` and `OPENPDA_CUDA_ROOT` override the discovery.
`CUDA_OFFLINE.md` has the mechanism and the measured load times (its MinGW
sections are historical).
