# STM32 benchmark fixture

> **Not tracked.**  The boards below are local inputs and are gitignored; only
> this README is in the repository.  Copy them here to run the benchmark or the
> board-dependent tests.

Pinned benchmark input for the `cmiv-stm32f103c8` STM32F103C8T6 reference
design.  Performance decisions may use this board and
`tests/hades/HadesMicro/HadesMicro.kicad_pcb` only; s17, bare 4-layer and
17-open are correctness smoke tests.

## Files

| file | role | size | SHA-256 |
|---|---|---|---|
| `cmiv-stm32f103c8.kicad_pcb` | raw reference design, original outline, 240 tracks + 30 vias | 294759 | `DF7ECE4E0B633ED6FECAFBC9C35E1AD7482B6991E0D53C88D8E6773254DB20B7` |
| `cmiv-stm32f103c8-routed.kicad_pcb` | prepared routed reference: translated to (0,0), rectangular 49.05 x 34.05 mm outline | 288072 | `0860106BBF5D83F9C9C63CFB74EE279C735E6060021BAFE1E391A081D46DC901` |
| `cmiv-stm32f103c8-bare.kicad_pcb` | **router input**: routed reference with all tracks/vias stripped and `custom` pads downgraded to `rect` | 241346 | `ECF14BF5DC09EAF6C1E3AECBC01EC9687C1C6409D9C82FC518BB318FAC41AD7E` |

The bare input is byte-identical to the previously used
`%TEMP%\opencode\stm\b_bare.kicad_pcb`; the raw reference is byte-identical to
`orig.kicad_pcb` from the same directory.

## Provenance

- Source: KiCad 10.0 (`version 20260206`, `generator_version "10.0"`), title
  `cmiv-stm32f103c8`, date 2025-04-16.
- Prepared with `bench/bench_prepare.py`:
  `python bench/bench_prepare.py cmiv-stm32f103c8.kicad_pcb out/b`
  writes `b_routed.kicad_pcb`, `b_bare.text.kicad_pcb` and `b_bare.kicad_pcb`.
- `cmiv-stm32f103c8-routed.kicad_pcb` is that `b_routed` output;
  `cmiv-stm32f103c8-bare.kicad_pcb` is that `b_bare` output.
- The `-bare` file is the only router input.  Do not edit any pinned file.
  Regenerating from the raw reference must reproduce the hashes above; if it
  does not, stop and investigate before benchmarking.
- KiCad version for DRC: 10.0.8 (`kicad-cli --version`).

## Benchmark commands

Signals on the bare board, then GND on the signals output
(`build/openpda-route.exe`, default rules, no `--fanout`):

```powershell
build\openpda-route.exe --board tests\stm32\cmiv-stm32f103c8-bare.kicad_pcb `
    --output <out>\signals.kicad_pcb --phase signals --report <out>\signals.json

build\openpda-route.exe --board <out>\signals.kicad_pcb `
    --output <out>\gnd.kicad_pcb --phase gnd --report <out>\gnd.json
```

DRC on the final board (JSON separates `unconnected_items` from `violations`):

```powershell
D:\ProgramFiles\KiCad10\bin\kicad-cli.exe pcb drc --refill-zones --format json `
    -o <out>\drc.json <out>\gnd.kicad_pcb
```

Or run both phases, DRC and the log entry in one command:

```powershell
python bench\perf_bench.py `
    --router build\openpda-route.exe `
    --out-dir $env:TEMP\opencode\perf --tag <tag>
```

Add `--skip-hades` for a quick STM32-only run; `--append-log` appends the
printed entry to `PERF_TUNING_LOG.md`.

Record unconnected count, errors, warnings and total violations by class.
`lib_footprint_mismatch` warnings are an environment artifact (footprints are
not resolved against the installed libraries) and are counted separately from
router-created copper violations.

## Baseline

- Router report on the bare input: 65 open before (48 in the signals phase,
  26 GND after signals).
- Reference DRC (routed reference board): 0 unconnected / 32 violations, of
  which 28 are `lib_footprint_mismatch` warnings.
- Bare-board DRC (no routing): 65 unconnected / 31 violations
  (1 `copper_edge_clearance`, 2 `hole_clearance`, 28 `lib_footprint_mismatch`).
- Post-P0 router result: signals 48 -> 0 in 0.55 s, GND 26 -> 1 in 1.04 s;
  final DRC 0 unconnected / 31 violations.
  Board SHA-256: signals `A62C1C1324ADB94DE6E9E38F55A50A6D9CC0BA13BEB89F776E12A697F11902B9`,
  GND `11F399635DED4F1F23CF9C078FF76DD4EECA227216BC5BCCFD8C38A172D611B3`.
