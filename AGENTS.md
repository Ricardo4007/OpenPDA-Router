# AGENTS.md

Instructions for coding agents working in the OpenPDA-Router project.

## Read first

1. `README.md` — layout, build and test commands.
2. `ARTIFACTS.md` — current delivery, profile and rebuild command.
3. `PERF_BACKLOG.md` — workstreams and acceptance rules.
4. `PERF_TUNING_LOG.md` — per-change A/B evidence and decisions.
5. `BUG_AUDIT.md` — fixed and known-open defects.
6. `tests/README.md` — test suites and the local-fixture policy.

## Working rules

- **Clang only.** The supported build is Clang 23.1.5 `clang-cl`
  `/O2 /arch:AVX2 /MT -flto` plus PGO via `build/build_llvm.ps1`.  GCC builds,
  GCC PGO, GCC binaries and GCC-vs-Clang comparisons are retired; do not
  reintroduce them.
- **Two performance boards only**: `tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb`
  and `tests/hades/HadesMicro/HadesMicro.kicad_pcb` (both are local inputs and
  are not tracked; put copies in place before running a gate).  s17, bare
  4-layer and 17-open are correctness smoke tests, not benchmarks.
- **Never trade quality for speed.**  Exact changes must be SHA-256 identical on
  both benchmark boards with the same opens and DRC classes.  Gated changes must
  not increase unconnected nets, DRC errors or router-created violations; get
  explicit owner approval first and carry an explicit A/B in
  `PERF_TUNING_LOG.md`.
- **GPU window parity is a correctness P0**: fix `field_gpu`/kernel window
  handling before calling `--gpu` supported.  The CPU fallback/self-check is a
  safety net, not a substitute for parity.
- Every performance change gets a `PERF_TUNING_LOG.md` entry.  Freeze the
  profile after a retrain; two builds from one frozen profile must be
  byte-identical.
- Parallelizable work may be delegated to subagents by lane, but shared files
  have one writer at a time and nothing merges without the quality gate.
- The Python pipeline in the sibling `../OpenPDA/` project consumes
  `build/openpda-route.exe` when present.  Keep the CLI/report schema compatible
  unless OpenPDA is updated in the same change.

## Definition of done for a change

- Code, tests and docs updated together when behavior/schema changes.
- `pwsh -File build/build_tests_llvm.ps1` and the `-SkipLto` profile pass.
- Exact changes reproduce the four board SHA-256 values (from the local board
  copies) and all counters.
- Report unresolved risks; do not hide them in a commit message.
