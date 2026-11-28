# Native router benchmarks

Performance decisions use exactly two boards (`PERF_BACKLOG.md`):

- **STM32**: `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb` (pinned fixture,
  SHA-256 `ECF14BF5...`; see `tests/stm32/README.md`), signals then GND.
- **Hades Micro**: `tests/hades/HadesMicro/HadesMicro.kicad_pcb` (SHA-256
  `7265FC8B...`), via `hades_route.py`.

Both boards are local inputs and are not tracked by git; the STM32 copy is
described in `tests/stm32/README.md`, the Hades Micro design comes from the
upstream HADES hardware project.

s17, the bare 4-layer board and 17-open are correctness smoke tests only.  GCC
is retired; every build in this directory means the Clang binary from
`build/build_llvm.ps1`.

## One command per entry

Set `KICAD_HOME` to the KiCad installation directory if it is outside the
detected Windows locations. The STM32 checks and Hades refill/DRC driver
use its `bin/kicad-cli.exe`.

```powershell
python bench\perf_bench.py `
    --router build\openpda-route.exe `
    --out-dir $env:TEMP\opencode\perf --tag <tag>
```

It runs STM32 signals/GND, records opens, wall, output SHA-256 and KiCad DRC
counts by class, runs the Hades bench driver, writes `<out-dir>/perf.json`, and
prints a `PERF_TUNING_LOG.md` entry.  Add `--skip-hades` for a quick run;
`--append-log` appends the entry (the script never edits the log otherwise).
`PERF_TUNING_LOG.md` is append-only and has the acceptance gates.

## Scripts

Run paired comparisons on the fixed four phases from the repository root,
using a fresh output directory for each series.

```powershell
python bench/compare_phases.py --baseline build/openpda-route.exe `
    --candidate trial build/openpda-route-trial.exe --rounds 4 --out-dir build/compare-trial
```

Repeat `--candidate NAME EXE` to compare several binaries. The script pins
both input digests, strips Hades once without refill, and runs an untimed
reference to produce the shared GND inputs. It interleaves the timed processes
and checks board bytes and non-timing report fields on every run.
`inputs.json` records the inputs and binary hashes, `samples.jsonl` holds the
raw router and process times, and `summary.json` gives paired per-phase and
four-phase speedups. Use `perf_bench.py` for the KiCad DRC and refill gate.

Omitting a mode flag exercises each executable's own default. To compare
the current CPU default against the ordinary field on the same executable,
use `--candidate off build/openpda-route.exe --unfocused-candidate off`.
Use `--focused-candidate NAME` to explicitly enable the mode on a candidate.
For either explicit mode the comparison checks board hashes and routing
outcomes and records the actual `field_relaxations` for each run.

- `perf_bench.py` — two-board entry above.
- `hades_route.py` — full Hades chain: strip, signals, GND, refill, DRC,
  optional post-refill prune, close rounds.  `--router` selects the binary.
- `bench_prepare.py` — make an arbitrary board routable: translate to (0,0),
  replace the outline with its bounding rectangle, write `_routed`,
  `_bare.text` and `_bare` (tracks stripped, `custom` pads downgraded).
- `strip_tracks.py` — remove tracks/vias, optionally re-origin.
- `make_project.py` — write the `.kicad_pro` whose netclass matches the router
  rules; kicad-cli otherwise falls back to 0.2 mm and misreports a 0.15 mm
  board.
- `drc_counts.py` — print unconnected/violation counts for one or more DRC JSON
  files.
- `check_cli_docs.py` — keep `CLI.md` in sync with the parser.

## Builds used for measurement

- **Dev screening** (fast, low layout noise): `build/build_llvm.ps1
  -SkipPgo` on **both** sides.  With `/Brepro` it is byte-reproducible across
  object directories, so small deltas are visible.
- **Delivery gate** (final claims): `build/build_llvm.ps1` with the frozen
  profile recorded in `ARTIFACTS.md` on **both** sides; two builds are
  byte-reproducible.
- Never mix tiers (`-SkipPgo` vs PGO).  PGO alone is worth ~7-10% here.
- Tests: `build/build_tests_llvm.ps1` (LTO) and `-SkipLto` (diagnostic).
- Record the binary SHA-256 and, for PGO, the profile SHA-256.

## Rules of measurement

- Record router-only and full-bench wall separately (`PERF_BACKLOG.md` E10).
- Use `kicad-cli pcb drc --refill-zones`; the refill is not byte-stable, so
  record the numbers and the input hash, not the refilled board hash.
- Exclude `lib_footprint_mismatch` from router-created violations: it is an
  environment artifact (footprint libraries are not resolved).
- An exact change must reproduce the baseline board SHA-256 on both boards; a
  gated change needs the A/B and must not increase opens, DRC errors or
  router-created violations.
