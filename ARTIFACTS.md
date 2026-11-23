# Router artifact manifest

Updated: 2026-11-20 (cleanup: scratch binaries, object dirs and retired GCC
tooling removed; the delivery was retrained on the cleaned source and the
manifest below is current).  `build/` is gitignored; this file is the
durable record of which binary is the delivery and what produced it.  The
delivery binary, the frozen profile and the benchmark boards are local inputs
and are not tracked by git, so the hashes below describe the owner's copy.

## Current delivery

- File: `build/openpda-route.exe`
- SHA-256: `DF5EC1D46B743D3E543915CA63BB56A8A186BB56FCB95178399C6CA6EE23C2E6`
- Build: Clang 23.1.5 `clang-cl /std:c++latest /O2 /MT /EHsc /arch:AVX2 -flto`
  plus PGO, via
  `pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-clean.profdata -Out build/openpda-route-final.exe -ObjDir build_llvm_final`
  (the result was copied to `openpda-route.exe`).  The frozen profile is
  `profiles/openpda-clean.profdata`, SHA-256
  `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1`
  (retrained on the cleaned Batch 1-3 + A3 source, pinned STM32/Hades,
  `--threads 1`).
  Linking uses `/Brepro`; with a frozen profile two builds are byte-identical,
  and a `-SkipPgo` build is also byte-identical across object directories.
  The compiler embeds the source path, so a build from a different checkout
  location has a different SHA even with the same profile; compare binaries
  built from the same checkout, not across copies of the tree.
- Contents: E0 GPU window parity, E1 instrumentation, A1 fast division,
  C1 cluster spatial index, B1 wasted-precompute skip, E4 retrained profile,
  B2 certified sealed-window termination, A7 single dist fill, A5 source
  bitset, B4 zero-pass stop, C7 pad-flag cache, C8 score scratch,
  A6 heap pool, A8 seal-certificate coordinates, C4 deferred incumbent score,
  C2 append-only index, C3 per-item cell cache, C6 cached pad guard base,
  A3 packed 32-bit cell record, plus the 2026-11-20 cleanup and the
  `make_grid` layer-cell overflow guard.  Kernel/cubin unchanged.
- Source: router source hash
  `E08FDCE43DFC8670F7A1CF5816B64CF28C28830D20E9C6CB52CD22390AB62B6A`
  (sha256 over `src/*.{cpp,hpp,inc,cu}` and `include/**/*.hpp`; the hash now
  uses the split project's relative paths).
- Gate: full Clang suite green under LTO
  (`build/clang-tests-clean-lto`) and the no-LTO diagnostic profile
  (`build/clang-tests-clean-diag`); CLI-doc check exit 0; exact STM32/Hades
  board hashes.

## Historical controls (hashes retained, files removed)

The 2026-11-20 cleanup kept only the current delivery and the P0 backup in
`build/`, with the frozen profile under `profiles/`.  The controls
below were deleted to stop the tree from accumulating hundreds of one-off
binaries; their SHA-256 values are kept here for archaeology and for the tuning
log, but the files are no longer on disk.  The full A/B history is in
`PERF_TUNING_LOG.md`.

| file | purpose | SHA-256 |
|---|---|---|
| `openpda-route-p0.exe` | P0 early-stop delivery | `2915456AAA1C9C56DBFC6A8E5D97C2CD71EF1C57DECD8644D6B2AFF5DBA90D3E` |
| `openpda-route-e1-pgo.exe` | E1 accounting baseline | `7F25CB3E752802ED04A363E361372AE571ADEAB188251EE097B327F470FD7D64` |
| `openpda-route-a1-pgo.exe` | A1 fast-division PGO | `0E5FB88166CAEE4C24E4503C23927B3A560F55F642A9F7591C944A82A73FF51C` |
| `openpda-route-c1.exe` | C1 cluster-index control | `40732A318203F9747C5332495A15E321C763F5037F9D6ABB3F30858E60DA48FC` |
| `openpda-route-merged.exe` | E0+E1+A1+C1 merged delivery | `0E6F9F716A896025415C6311351183BD36E5C21C9F367DB5F5F2A1E69F1C85E4` |
| `openpda-route-b1-pgo.exe` | B1 candidate (pre-E4 profile) | `7D61FD06E6DE8C1177199384036ADB88ACB6C39ABE944A36819D996DDDD933B9` |
| `openpda-route-e4e.exe` | E4-retrained pre-B2 delivery | `A74ADE9E3C39B7F2877F500125A0F003F3F596844EAC330D2D91F7FB9F328680` |
| `openpda-route-b2-dev.exe` | B2 dev screening build | `BD1AEEC86079BBBEC75E0152A7BA54F5F55CA96153B57303879C162EBD264BF1` |
| `openpda-route-b2.exe` | B2 delivery (pre-Batch 1) | `7BCBD2F9074A086D3A53CBE25CE5F8B259ABE6B6641E9A338A20BCA08907B863` |
| `openpda-route-base-dev.exe` | pre-B2 matched `-SkipPgo` control | `48593FB3AC3966A84BEAC8187BC918B6F8C4C5723CC10EE259D6BC4C849E3D3F` |
| `openpda-route-final-retrain.exe` | B2-source retrain, neutral | `929C4E6C4E1AF351BF15F4EDA4D460E8C660A251C456733E23E155C4F0AE3FEF` |
| `openpda-route-b1-final-dev.exe` | Batch 1 final `-SkipPgo` | `0EA19D0AC5FF5CAADDEC4E26C3E70B4D9FD10DCE237228388399CF18257B8DAA` |
| `openpda-route-b1-final-retrain.exe` | Batch 1 delivery (previous) | `F9B5D7EFB2B3DD3BF2712BA30C6FB13D1B8360337E8A7CFBFDC8217A2847920B` |
| `openpda-route-b2-final-pgo.exe` | Batch 2 delivery (previous) | `74A7C26664A95B3A698667E2C5C710A1009C40EEB2D076C23C904276A040944F` |
| `openpda-route-b3-final2-pgo.exe` | Batch 3 delivery (previous) | `32E88C8C63C488FCF983CFAC28FF115096499D034B479ABC13A5FF26985C6B84` |
| `openpda-route-b3-final2-dev.exe` | Batch 3 final `-SkipPgo` | `14AD05205846DD2EAAD3C21B91C0CA2A73C5E9C3AF617818772FDBF86AA2B2F7` |
| `openpda-route-a3-retrain.exe` | A3 delivery candidate | `93CA053993AC58CB207A4FFD3A515E30657EBCD53D036CD0FD95AE90A2C7F704` |
| `openpda-route-gpu.exe` | E0 GPU-fix `-SkipPgo` build | `D60C7A25C5BC50509567B18BFEB92ECE29B6A3705902597FAE413EE507C9D68A` |

## Historical profile hashes (only the current profile is retained)

| file | purpose | SHA-256 |
|---|---|---|
| `openpda-clean.profdata` | current delivery profile (cleaned source) | `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1` |
| `openpda-b3.profdata` | Batch 3 profile (previous delivery) | `2ECC0F930F1D71758A6F182F325854E5CA19EFA4AEA8BA2AE11F05E0FF994781` |
| `openpda-b2.profdata` | Batch 2 profile | `846D95BB67AA88A75453CF4062CC3FD6C8F51E3C484E872EA609449E8676D602` |
| `openpda-b1.profdata` | Batch 1 profile | `8F5F5614E559577BD9D09E64AA205F87040692B1477636A63123344D5E5AF92F` |
| `openpda-e4.profdata` | E4 profile (pre-Batch 1; do not pair with later source) | `ACEEF94B2F8F9D59F445AA17AFF512CEACD8BFAB0DCA9EB30D4D8EDA5B00C2E5` |
| `openpda-final-retrain.profdata` | B2-source retrain (neutral) | `C0A2E6E4789B1A23AD5E95DA0F808DC37D2F9AB47B9A26AA080BD79F48975A8B` |

Older historical binaries (`openpda-route-llvm*`, `-o3*`, `-gcc*`, etc.) are
not retained on disk after the cleanup; the values above are the durable record.
Do not use any historical binary for A/B or delivery.

## Benchmark fixtures

| file | SHA-256 |
|---|---|
| `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb` | `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E` |
| `tests/stm32/cmiv-stm32f103c8.kicad_pcb` | `DF7ECE4E0B633ED6FECAFBC9C35E1AD7482B6991E0D53C88D8E6773254DB20B7` |
| `tests/stm32/cmiv-stm32f103c8-routed.kicad_pcb` | `0860106BBF5D83F9C9C63CFB74EE279C735E6060021BAFE1E391A081D46DC901` |
| `tests/hades/HadesMicro/HadesMicro.kicad_pcb` | `7265FC8B3A9F1D244AAEB9A458F27F0B586F7F758EF02F9084EEC0352CC5D26C` |

## Rebuild and check

```powershell
# Reproducible delivery from the frozen profile (two builds are byte-identical)
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-clean.profdata `
    -Out build/openpda-route-final.exe -ObjDir build_llvm_final

# Retrain from scratch on the pinned STM32/Hades boards (profile will differ;
# record the new profile hash and binary SHA together)
pwsh -File build/build_llvm.ps1 -Out build/openpda-route-merged.exe `
    -ObjDir build_llvm_merged

pwsh -File build/build_tests_llvm.ps1 -OutDir build/clang-tests-final-lto
pwsh -File build/build_tests_llvm.ps1 -SkipLto -OutDir build/clang-tests-final-diag
python bench\perf_bench.py --router build\openpda-route.exe `
    --out-dir $env:TEMP\opencode\perf --tag <tag>
```

`/Brepro` makes `-SkipPgo` builds byte-identical across object directories.
PGO builds are byte-identical **only with the same frozen profile**; retraining
produces a different profile and therefore a different layout.  Any rebuild
changes the SHA; update this file and the tuning-log entry together.
