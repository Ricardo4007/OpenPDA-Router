# Router artifact manifest

Updated 2026-11-28. The executable, frozen profile and board fixtures are
local files. The manifest records the hashes used for this delivery.

## Current delivery

OpenPDA's native routing pipeline uses `build/openpda-route.exe`, built from
source commit `bc39ae4` with Clang 23.1.5, AVX2, LTO and PGO. CPU routing
uses certified search windows by default. Use `--no-focused-field` for an
ordinary-field comparison. Every copper layer defaults to a planar cost
multiplier of 1. Add `--layer-cost F.Cu=2` to favor other layers.
[Layer pricing measurements](PERF_TUNING_LOG.md#matched-four-phase-timings)

| Delivery artifact | SHA-256 |
|---|---|
| `build/openpda-route.exe` | `892122DD95D17429BCB2309E3164931C0B34FFE1490C8F293A4D29F4DB9754CB` |
| `profiles/openpda-focused-default-8cf9d665c506.profdata` | `8CF9D665C506EA6454C268C13D17307C9156655BE4EDEE8F8113555551CCC783` |
| Native sources and headers | `77172C0DD04B3643751626628E006F10EB8EDCE71154AFDC7132542222CBB4A4` |

Training used `-TrainMixed -TrainFocused` with N32, STM32 and Hades, including
a `B.Cu=3` workload and explicit ordinary-field runs. The trained executable
and a rebuild from the frozen profile produced the same binary. With both unit
prices and `F.Cu=2`, default and explicit on matched the previous focused
outputs and counters. Explicit off matched the previous ordinary outputs and
counters. [Delivery checks and headroom](PERF_TUNING_LOG.md#focused-cpu-default-and-remaining-headroom)

| Stable router output | SHA-256 |
|---|---|
| STM32 signals | `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9` |
| STM32 GND | `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3` |
| Hades signals | `1DFAB4B437DB1E140BD47C1016CC43988A9FF88D1537F9EA2C15252448808D04` |
| Hades GND | `60C8BE644FF002A188B0578316677FE8D4DB6894AA7A20C997AF38CF17F0B7A8` |

### Source build with corrected cubin selection

Commit `967061b` synchronizes the embedded kernel hash with the checked-in
CUDA source. The regenerated 23,520-byte `sm_89` image is byte-identical
to the previous image. Two Clang builds from this source and the frozen
default-focused profile produced `6BBE2AB3BEE34512CEFB882A20B93631420C177F0A8AE591DA170207E6447971`.
The native source hash is `F2DA972827A4C4B87C494DEBE29FEB6129E6AC38ED44F0F5BFDE736B29B7111A`.
The local pipeline executable listed above is still the `bc39ae4` delivery.
[CPU, GPU and KiCad replay](PERF_TUNING_LOG.md#embedded-cubin-source-check)

## Tenfold research build

The round-7 unit-price control from `ee7045c` is retained for performance comparisons.
The previous delivery from `8d2ba7b` is retained at `build/openpda-route-weighted.exe`
(`8BB2CB1C98E3BE8476839153DB61F4136A492F5C7E3BB24C59AFC10F33E1AF39`).
It uses the original opt-in CPU field default.

| Research artifact | SHA-256 |
|---|---|
| `build/openpda-route-tenfold.exe` | `1454BC637A7055A2DFDA4CBCC2FF19F73FEC7766AE9F00C14B96F56D198349CC` |
| `profiles/openpda-tenfold-r7-9766ce12055d.profdata` | `9766CE12055DF82E2FCADC56FD693C95DCAD49214AF4380A313094B55F7F6DB6` |
| Round-7 native sources and headers | `E7870979FBDFB45A1E23E8E2A7FBD012620D4D15DFB43B9116D7B8DDB2F41195` |

Use `--focused-field` on the research binary to enable the certified terminal
windows. The experimental profile was trained on N32, STM32 and Hades with
`-TrainMixed -TrainFocused`. The training build and a second build from the
frozen profile produced the same binary. Run this command from `ee7045c`.

```powershell
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-tenfold-r7-9766ce12055d.profdata `
    -Out build/openpda-route-tenfold.exe -ObjDir build/tenfold-rebuild-obj
```

The first research build, from `87ce864`, is retained as
`build/openpda-route-tenfold-r1.exe` (`40BCB0B663CFAA429D9BD4A476899CC31C98FDB33F1A775278ABF5CBF8278EA6`).
Its frozen profile is `profiles/openpda-tenfold-29c8dfe5cb82.profdata`
(`29C8DFE5CB82248FF13A66E0270415E79705058ADB775EB6E3E383FD9B7F02FB`).
The second research build, from `4e0e3cd`, is retained as
`build/openpda-route-tenfold-r2.exe` (`CFB44496F8A9A4ADF2AC6942D985538DEFB12CD269DC2621F3B906FEFBC48C01`).
Its frozen profile is `profiles/openpda-tenfold-r2-b72445347bcb.profdata`
(`B72445347BCB07FCF8B0914FC09FD6EB093AFC0126B157878C9076A58B361BDC`).
The third research build, from `eff77a5`, is retained as
`build/openpda-route-tenfold-r3.exe` (`BCC3126AAFA681B1DD8E49EE189D0335D2D5846EA007B52E5AB881D2FD097660`).
Its frozen profile is `profiles/openpda-tenfold-r3-b5b8683df8e2.profdata`
(`B5B8683DF8E296D794F13682170F491259FA3AF2BA73C70D63CA06C70781D834`).
The fourth research build, from `dfce0a0`, is retained as
`build/openpda-route-tenfold-r4.exe` (`A261A5DF4B657930A47800036CFDED018D8D3074EAD830E3BEE827E41E4A13DC`).
Its frozen profile is `profiles/openpda-tenfold-r4-7169e4cf1c0f.profdata`
(`7169E4CF1C0F128139348F2177DD3F9BDEE8A52752638232692B5000F24EC7A2`).
The fifth research build, from `3d508ed`, is retained as
`build/openpda-route-tenfold-r5.exe` (`066AA7E5F5CEE757ED3E7B89C04146047DE9EA9FF8D87830582A5D844748162B`).
Its frozen profile is `profiles/openpda-tenfold-r5-ad34dc517622.profdata`
(`AD34DC517622D0FE81B00AD7571D47CF64CA9E901BBBACDC5AFD41CFFDE60A22`).
The sixth research build, from `7138186`, is retained as
`build/openpda-route-tenfold-r6.exe` (`CB0BFD3B0E78722CCB588D878EA4465BDAB1E9A396F918292B890BCD1E21C32F`).
Its frozen profile is `profiles/openpda-tenfold-r6-10d6262d8b04.profdata`
(`10D6262D8B0406CC1D4FC824F342F82912BD34682833D917B4B422EA851594D4`).
The [seventh-round log](PERF_TUNING_LOG.md#tenfold-exploration-seventh-round-2026-11-28)
records the current comparisons, correctness checks and alternative prototypes.

## 2026-11-27 delivery

- Archived executable `build/openpda-route-release-cd95218.exe` from `cd95218`, SHA-256
  `F4531B7DB0447996CD5E754A28D739C88B6B5589F6F1C13451ED001C9303B4BA`.
- Frozen profile `profiles/openpda-field-mixed.profdata`, SHA-256
  `802930C5544C70E3F4335AB3215A2B99FC14B727255D6CD0148508180F6E20BE`.
  Training combined the N32 functional workload with STM32 and Hades.
- Source hash `ACCBB59FFBBB1852BE9E595F5F946E336B654886E7453BD6F02B040EB3F58B19`.
  Clang 23.1.5 `clang-cl /O2 /MT /arch:AVX2 -flto`. Two independent builds from this frozen profile reproduced the executable.
- Default mode preserved every stable board hash and non-timing report field.
  The optional `--stitch-source-proof` preserved the same boards and outcomes
  and reduced field-work counters where the proof succeeded. Both Clang test
  profiles passed GPU parity. Four N32 functional replays passed with KiCad 10.0.8.
  [Paired timings and DRC results](PERF_TUNING_LOG.md#retrain-and-four-phase-comparison)

## 2026-11-26 delivery

The build command in this historical entry applies to the listed source snapshot.

- Retained executable: `build/openpda-route-memo-pgo.exe`
- SHA-256: `5DB4F6FE2EEA8B9F9ABA29040066B4E763B9FB51B803B66EEB93E79294CC3590`
- Toolchain: Clang 23.1.5 `clang-cl /std:c++latest /O2 /MT /EHsc /arch:AVX2 -flto`
  with the frozen PGO profile below. Two builds from this checkout gave the
  same SHA-256. The profile was trained on copied N32 signals, automatic
  refinement, connected planning and report workloads.
- Frozen profile: `profiles/openpda-memo-n32.profdata`, SHA-256
  `F47D315F07D0F88F7E70C0143C42F4B7FC1FE438C9CA485F40DC963BEE0DFB37`.
- Source hash: `89E13ED56E769141C802A2618AB6ACCDD2E4B80010CC8BBB604CFE51C6B82E3A`.
- Rebuild:
  `pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-memo-n32.profdata -Out build/openpda-route-memo-pgo.exe -ObjDir build/memo-pgo-repro-obj`.
- Gate: both native Clang profiles passed with N32 Rev F, including GPU
  window parity. The KiCad 10.0.8 replays are recorded in
  `build/memo-local-regression/summary.json`,
  `build/memo-topology-regression/summary.json` and
  `build/memo-n32-delivery/summary.json`. See [Stage 5](PLAN_STAGE5.md).
  The STM32 and Hades hashes later in this manifest are historical references.

The first Stage 5 delivery is retained as `build/openpda-route-stage5-initial.exe`,
SHA-256 `AA1CBBBCC0776D65C97C6D02031AE7B0B46948A824189556A9C5D21BFCB46AA9`.

The local-routing Stage 5 delivery is retained as `build/openpda-route-stage5-complete.exe`,
SHA-256 `7E741A28CA18CFC72E593F0FA65F49084F8E038F8E427A1780B65DC486A5876F`.

The first topology delivery is retained as `build/openpda-route-stage5-topology.exe`,
SHA-256 `9123797D92175A894149AB0721C7D99B288ECD45E4B50565A9DE6CCCB50B5B9D`.

The preceding closeout delivery is retained as `build/openpda-route-stage5-closeout.exe`,
SHA-256 `745770FBEE955C853E905B298C2B9BC891D8F1C522531735A26B183C210252DB`.

The previous `DF5EC1D46B743D3E543915CA63BB56A8A186BB56FCB95178399C6CA6EE23C2E6`
delivery is retained locally as `build/openpda-route-stage4.exe`. It used the
same frozen profile.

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

## Current and historical profile hashes

| file | purpose | SHA-256 |
|---|---|---|
| `openpda-focused-default-8cf9d665c506.profdata` | default-focused CPU delivery | `8CF9D665C506EA6454C268C13D17307C9156655BE4EDEE8F8113555551CCC783` |
| `openpda-tenfold-r8-48cbd6d1d2ef.profdata` | previous weighted CPU delivery | `48CBD6D1D2EF27A0500B4C307FBFF2E8BE04EBC29D59E8913EA3D30E44B340A5` |
| `openpda-field-mixed.profdata` | 2026-11-27 N32 and dual-board delivery | `802930C5544C70E3F4335AB3215A2B99FC14B727255D6CD0148508180F6E20BE` |
| `openpda-memo-n32.profdata` | 2026-11-26 N32-trained delivery | `F47D315F07D0F88F7E70C0143C42F4B7FC1FE438C9CA485F40DC963BEE0DFB37` |
| `openpda-clean.profdata` | preceding delivery profile (cleaned source) | `7BDFB575BFB8FF298748D37C962D0357BAD778DAB0474A2ED1AFD5277AC96EA1` |
| `openpda-b3.profdata` | Batch 3 profile (previous delivery) | `2ECC0F930F1D71758A6F182F325854E5CA19EFA4AEA8BA2AE11F05E0FF994781` |
| `openpda-b2.profdata` | Batch 2 profile | `846D95BB67AA88A75453CF4062CC3FD6C8F51E3C484E872EA609449E8676D602` |
| `openpda-b1.profdata` | Batch 1 profile | `8F5F5614E559577BD9D09E64AA205F87040692B1477636A63123344D5E5AF92F` |
| `openpda-e4.profdata` | E4 profile (pre-Batch 1; do not pair with later source) | `ACEEF94B2F8F9D59F445AA17AFF512CEACD8BFAB0DCA9EB30D4D8EDA5B00C2E5` |
| `openpda-final-retrain.profdata` | B2-source retrain (neutral) | `C0A2E6E4789B1A23AD5E95DA0F808DC37D2F9AB47B9A26AA080BD79F48975A8B` |

Older historical binaries (`openpda-route-llvm*`, `-o3*`, `-gcc*`, etc.) are
not retained on disk after the cleanup; the values above are the durable record.
Use the archived `openpda-route-release-cd95218.exe` as the original-release
control when reproducing the tenfold comparisons.

## Benchmark fixtures

| file | SHA-256 |
|---|---|
| `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb` | `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E` |
| `tests/stm32/cmiv-stm32f103c8.kicad_pcb` | `DF7ECE4E0B633ED6FECAFBC9C35E1AD7482B6991E0D53C88D8E6773254DB20B7` |
| `tests/stm32/cmiv-stm32f103c8-routed.kicad_pcb` | `0860106BBF5D83F9C9C63CFB74EE279C735E6060021BAFE1E391A081D46DC901` |
| `tests/hades/HadesMicro/HadesMicro.kicad_pcb` | `7265FC8B3A9F1D244AAEB9A458F27F0B586F7F758EF02F9084EEC0352CC5D26C` |

## Rebuild and check

Use the release source commit listed above for these delivery commands.

```powershell
# Reproducible delivery from the frozen profile (two builds are byte-identical)
pwsh -File build/build_llvm.ps1 -Profile profiles/openpda-focused-default-8cf9d665c506.profdata `
    -Out build/openpda-route.exe -ObjDir build_llvm_final

# Retrain on copied N32 fixtures and the two performance boards (profile will differ;
# record the new profile hash and binary SHA together)
pwsh -File build/build_llvm.ps1 -TrainMixed -TrainFocused -Out build/openpda-route-retrained.exe `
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
