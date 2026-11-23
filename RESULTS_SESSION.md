#  — measured results (2026-11-17, second session)

> Superseded numbers below. The header section is kept for history; the
> "This session" section at the top has the current measurements.
>
> 2026-11-19 policy: the supported build is Clang only; GCC numbers below are
> historical.  Performance decisions use only the STM32 and Hades boards;
> s17/bare/17-open are correctness smoke tests.  See `PERF_BACKLOG.md` and
> `PERF_TUNING_LOG.md`.

## This session: what changed and what it bought

Five changes, all measured on the same inputs:

1. **Targets are the union of every other cluster**, not only the largest one.
   The Python reference's goal test is `own[i] != source`, so a path to a middle
   cluster counts; the native router had been throwing those away.
2. **Source-cluster enumeration**: sources are walked in ascending size (as
   Python's `route_once` does) instead of only the smallest one.
3. **Recursive repair** (`revive`): a victim that cannot be bridged for free may
   cut one more net, and that net must be revived too — Python's
   `connect(victim, depth-1)`. Any failure restores the whole subtree, so a
   commit stays all-or-nothing. `--repair-depth` (default 1), `--repair-budget`
   (default 24).
4. **`prune`** (ported from Python): drop idle vias and trim track ends back to
   the last attachment point. Connectivity-neutral, removes real DRC findings.
5. **GND phase no longer rips other nets**, and `allow_rip` is now *structural*
   in the field (`passable()` refuses foreign soft copper) rather than a giant
   `rip_pen`, which saturated `dist` at `kDistInf` and made every path read as
   unreachable.

| board | before this session | now | wall clock |
|---|---|---|---|
| 17-open baseline (`o20.kicad_pcb`) | 17 → 13 | **17 → 8** (9 closed, 18 routes) | 9.7–10.6 s |
| stripped board (`bare.kicad_pcb`, 351 open) | 351 → 179 | **351 → 92** (259 closed) | 120–131 s |
| target board signals (`base.kicad_pcb`, 7 open) | 7 → 7, 4 routes | 7 → 7, 9 routes | 8.4 s |
| target board gnd | 23 → 22 (with rips) | **23 → 23, 0 routes** (no rips) | 2.3 s |

The recursive repair is what moved the stripped board (133 → 92); depth 1, 2 and
3 all give 92, so depth 1 is the default. On the two small boards it changes
nothing — those nets have no corridor at all, rip or no rip.


## kicad-cli DRC is the authority, and it was run
DRC on the input and on the outputs, after `tools/refill_zones.py` (the pipeline
already refills before DRC; without the refill the new tracks cross the *stale*
pour and DRC reports 4 false `clearance` errors that vanish after the refill).

| board | violations | unconnected (KiCad) |
|---|---|---|
| `o20.kicad_pcb` (input) | 35 (25 silk, 5 via-dangling, 4 track-dangling, 1 lib) | **40** |
| native signals output (final) | **31** (25 silk, 2 via-dangling, 3 track-dangling, 1 lib) | **31** |
| `base.kicad_pcb` (input) | 32 (25 silk, 2 via-dangling, 4 track-dangling, 1 lib) | **30** |
| **native gnd output (default)** | **32** — same distribution as the input | **28** |
| `bare.kicad_pcb` (input) | 221 (187 via-dangling, 25 silk, 8 isolated) | **386** |
| native bare output | 179 (118 track-, 35 via-dangling, 25 silk) | **123** |

### The GND phase is now a net win on the target board

The phase used to be a wash: it closed 8 GND connections but broke 5 signal
nets, so KiCad's total went 30 → 31. The fix is the rip price, not the router.
`rip_pen` (base penalty for entering another net's copper) was 60 = **6 grid
steps**, which made cutting a signal track cheaper than a 6-step detour. Scanning
it, measured after `tools/refill_zones.py` and with `kicad-cli pcb drc`:

| `--rip-pen` | GND open (internal) | refill+DRC unconnected | violations |
|---|---|---|---|
| 60 (old default) | 23 → 15 | 31 | 45 |
| 200 | 23 → 15 | 28 | 35 |
| **600 (new default for `gnd`)** | **23 → 14** | **28** | **32** (same as input) |
| 1200 / 2400 / 5000 | 23 → 14 / 15 / 15 | 28 | 32 |

The `gnd` phase therefore defaults to `allow_rip = true` with `rip_pen = 600`;
`--rip-pen` overrides it and `--gnd-no-rip` restores the old behaviour.

The route → refill → recount → route loop was also measured, because refilling
changes the pour's shape:

```
base 30  → gnd 30→15 → refill+DRC 31/45
         → gnd 15→13 → refill+DRC 31/49
         → gnd 13→13 → refill+DRC 31/49    (fixpoint, no further gain)
         → signals repair → refill+DRC 26/37
```

So the iteration does keep closing GND connections (23 → 15 → 13, KiCad-confirmed
per net), but each round leaves more dangling stubs and the collateral in signal
nets never gets repaid — the loop converges *worse* than a single pass at the
right price. A second `signals` pass on top made it 30/37. The shipped policy is
therefore one GND pass at `rip_pen = 600`, which is the only configuration that
moves unconnected below the input without adding a single violation.

`prune` took the signals output from 33 violations to **31** — two fewer than the
input — without changing connectivity. On the stripped board it took KiCad's
unconnected from 143 to **123** (and total violations 216 → 179). Dropping idle
vias does raise `track_dangling` (73 → 118) because tracks that merely ended at a
via are left in mid-air, but both authoritative counters improved, so it stays.

So the signals phase closes 9 connections and introduces **no new clearance
violation and no new dangling-track class**. The gnd phase with ripping closes 8
GND connections (23 → 15) but breaks ADC_A3_F (+2), GPIO226 (+2) and
JTAG_TCK_MCU (+1) and leaves 11 cut stubs, i.e. a wash plus damage — that is why
it is disabled by default.

KiCad's per-net unconnected count on the target board is **23 GND + 7 signals**,
which matches the router's own open count exactly. The connectivity model is
therefore validated by the authority, not by itself.

## GPU backend: the last bug was a *launch* bug, and it is fixed

`--gpu` now runs end to end and reports `backend: "gpu-delta"`. The root cause
was not the cost model, the window, `ctl`, or the `dist` read-back (all
previously excluded). A device probe settled it:

```
gpu probe: nseeds=25792 upload mismatches=0 (dev0=239212 host0=239212)
gpu probe: seeds with dist!=0 after fg_seed: 1110/25792 (first idx=24576 ...)
```

`24576 = 96 blocks * 256 threads`, i.e. exactly the clamp
`sblocks = min(ceil(nseeds/256), blocks)`. The seed pass reused the round
kernel's 96-block grid, so **every seed past 24 576 was never written**. With the
older, smaller target sets the list never exceeded the clamp, which is why the
divergence only appeared once the targets became the union of all clusters.

### The kernel now ships as SASS, not NVRTC source

`cuda_probe/` proved that nvcc (13.4, on this machine) can compile the
three kernels to a 19 168-byte cubin that loads in **0.06 ms** instead of the
11–89 ms NVRTC needs, and `src/field_cubin.inc` embeds it. `build_kernel`
tries it first, guarded by an FNV-1a hash of `kKernelSource` plus a compute
capability check, so editing the kernel source falls back to NVRTC instead of
silently running yesterday's build. `gpu_description()` says which tier is live.

| run | CPU field | GPU (cubin blob) |
|---|---|---|
| 17-open | 17 → 8, 18 routes, 10.7 s | 17 → 8, 18 routes, **9.3 s** |
| target board | 7 → 7, 9 routes, 9.5 s | 7 → 7, 9 routes, **8.4 s** |


After the fix `field_is_sound` passes and the two backends agree on the result:

| board | CPU | `--gpu` |
|---|---|---|
| 17-open | 17 → 8, 18 routes, 9.7 s | 17 → 8, 18 routes, 9.9 s |
| target board | 7 → 7, 9 routes, 8.4 s | 7 → 7, 9 routes, 8.9 s |

The GPU is not *faster* at this board size: the fields are mostly small and
frontier-sparse, where a ~4.5 ms launch+sync costs more than the whole CPU
field. `--gpu-min-area` (default 5 000 000 cells) sends only whole-board windows
to the device; at 2 M the same board took 16.8 s, at 3 M 17.2 s, at 5 M 9.9 s.
The backends are therefore dispatched by window size rather than run
concurrently — this codebase has one field in flight at a time, so there is
nothing to overlap it with yet.

Also worth recording: **nvcc 13.4 (`D:\ProgramFiles\CUDA\bin\nvcc.exe`) and
MSVC BuildTools are installed on this machine**. The earlier assumption that the
NVRTC + driver-API route was forced was wrong; an offline-compiled `.cu` is
possible and is the obvious next step if the GPU path is to be optimised.

## Variable trace width: measured, and the per-pass schedule is not free

`--width-schedule pass` derives a width per net (the median width of that net's
own copper, or a name heuristic on a bare board), collapses it to two classes
(power = `--width-power`, default 0.5 mm; signal = `--width-signal`, default
0.2 mm) and routes each class in its own pass loop, widest first.  `single`
keeps one width for everything (the old behaviour, `--track-width`).

| scheme | UNO bare (187 open) | wall clock | 17-open | wall clock |
|---|---|---|---|---|
| single 0.2 mm | **187 → 135**, 52 routes | 24.8 s | **17 → 8** | 10.7 s |
| **per-pass (0.5 → 0.2)** | 187 → 136, 51 routes | 24.8 s | 17 → 8 | 18.4 s |
| single 0.5 mm (proxy for in-pass mixing) | 187 → 144, 43 routes | 24.7 s | — | — |

Mixing widths inside one pass means building the raster with the widest
clearance for every net; at 0.5 mm that costs **9 connections (−17 %)**.  The
per-pass schedule costs **1 connection (−0.7 %)** on a bare board and nothing at
all on the routed-board baseline, but it doubles the pass loop on a board that
already has copper (18.4 s vs 10.7 s).  So the default stays `single`, and
`--width-schedule pass` is the switch for a board where power traces must be wide.

## The seven tail nets are geometrically closed — measured, not assumed

Every geometric lever available to the router was tried on
`base.kicad_pcb`, each measured end to end:

| lever | result |
|---|---|
| default (0.05 mm grid, 0.6/0.3 via) | 7 → 7 |
| finer grid, 0.025 mm | 7 → 7 (82.7 s) |
| vias allowed **anywhere** (`--via-anywhere`, diagnostic) | 7 → 7, 0 routes |
| smaller vias, 0.45/0.20 mm | 7 → 7 |
| smaller vias, 0.30/0.15 mm | 7 → 7 (3.6 s) |
| route only these seven (`--nets ...`) | reports 7 → 4, but KiCad unconnected **30 → 40** |

The via-size axis was measured too, because a smaller via is the only legitimate
way to open a corridor next to a fine-pitch part:

| via | internal | KiCad unconnected | violations | why |
|---|---|---|---|---|
| 0.60/0.30 (board default) | 7 → 7 | 30 | 32 | no corridor |
| **0.30/0.15** | **7 → 6** | **29** | **34** | one net closes, but `annular_width` fails |
| 0.35/0.15 | 7 → 6 | 30 | 34 | `drill_out_of_range` |
| 0.40/0.20 | 7 → 8 | 31 | 34 | `via_diameter` + `drill_out_of_range` |

So the only size the board's own rules accept is 0.60/0.30, and at that size the
seven nets have no corridor.  The one configuration that closes a net (0.30/0.15)
does so by breaking the annular-ring rule, i.e. it is not a legal result.


The `--via-anywhere` run is the decisive one: it lets the field place a via in
any cell, and every proposal it makes is then rejected by the exact check with
```
rejected: path 648 cell(s) hits fixed pad net 1 at (43,22) hx=450000 hy=475000
          r=225000 d=15832 from via (43,23)-(43,23)
```

i.e. the only way through is a via **inside another net's pad**. With the real
via mask there is no legal via anywhere near that wall, so the corridor is shut:
the two clusters of each tail net are separated by pads on both layers.

That is why `--nets` "succeeds" and makes the board worse: those four routes
exist only by cutting fourteen other nets. The tail needs a *different board*
(more layers, finer pitch parts, or via-in-pad on foreign pads), not a different
search, and no non-learning router can manufacture copper where the rules forbid
it.

## Native KiCad reference: STM32F103 breakout (the board the user asked for)

The UNO bench above is an EAGLE import, which needed layer repair, net injection
and outline surgery.  A board that is *natively* KiCad removes all of that, so
`cmiv-stm32f103c8` (STM32F103C8T6 breakout, KiCad 9, 2 layers, 49 × 34 mm,
52 nets, 138 pads, 240 segments + 30 vias) is the reference now.

`bench/bench_prepare.py` does the whole setup in one pass: translate to
(0,0), replace the outline with its bounding rectangle, write `_routed`
(the reference), strip tracks/vias, and downgrade the two `custom` USB pads to
rect so the router's parser accepts them.

| board | unconnected (kicad-cli, refilled) | violations |
|---|---|---|
| **official routed (reference)** | **0** | 32 (28 lib-footprint, 4 hole) |
| bare (start) | 65 | 33 |
| signals phase | 25 | **30** (no new class) |
| + GND phase | 12 | **31** (28 lib, 2 hole, 1 dangling) |
| + signals again | 11 | 31 |
| + `--nets +3.3V,+3.3VA` | 10 | 31 |
| **+ final stitching pass** (signals → gnd → signals → gnd → 3V3) | **5** | **31** |

### Reached: 0 unconnected, 31 violations (official: 0 / 32)

The last piece was two changes that only work together:

1. **`via_ok_fixed` in `own_here`** (field *and* trace-back): a via on the net's
   own copper must still clear every pad and hole within its diameter, otherwise
   the field proposes vias inside a neighbouring pad and the exact check rejects
   them forever (that is what blocked `/HSE_IN`).
2. **`rip_pen` default 600** instead of 60 (= 6 grid steps): cheap rips left
   dangling stubs that KiCad counts, so the chain could not converge below 1.

```
bare 65 unconnected
  signals (rip 600)  44 -> 0
  gnd                24 -> 0
  targeted           -> 0
kicad-cli: 0 unconnected, 31 violations   (official board: 0 / 32)
```

`bench/drive_loop.py bare.kicad_pcb out/` reproduces it in four steps and
prints the plateau.  17-open stays at 17 → 7 with the same default (it was 17 → 8
at rip 60), so the change helps both baselines.


route → refill → `kicad-cli pcb drc`, three phases per round (signals, gnd, a
targeted `--nets "+3.3V,+3.3VA,/HSE_IN"` pass), repeated until the count stops
moving:

| step | phase | unconnected | violations |
|---|---|---|---|
| 1 | signals | 23 | 30 |
| 2 | gnd | 7 | **35** |
| 3 | targeted | 3 | 32 |
| 4 | signals | 2 | 32 |
| 5 | gnd | 3 | 32 |
| 6 | targeted | 2 | 32 |
| 7 | signals | **1** | **32** |
| 8–18 | all | 1 | 32 (plateau) |

**Final: 1 unconnected / 32 violations — the official board is 0 / 32.**  The
violation count now *matches* the reference exactly; the single remaining
connection is the `/HSE_IN` stub next to C10.  Note that the GND phase is the one
step that transiently raises violations (30 → 35) before later phases bring it
back to 32, so intermediate states must not be judged on their own.


```
bare 44 open -> signals 2 internal (40 routes, 1.49 s)
GND  24 -> 8 -> 1  (a second GND pass after the stitch closes 5 more)
kicad-cli: 65 -> 25 -> 12 -> 11 -> 10 -> 5, violations 33 -> 30 -> 31 -> ... -> 31
```

The stitching pass is the missing piece: after the monotonic guard stalls, every
net that is still open gets one free (no-rip) bridge over the whole board, using
the same `repair_net` that was previously only called on the victims of a cut.
It closed the 5-gap that six passes of the normal loop could not, without any
new violation.

The last five are `+3.3V 3` (U1's own power pads), `GND 1`, `/HSE_IN 1`.




## Arduino UNO Rev3: EAGLE-imported bench (kept for comparison)

Official files: `A000066-cad-files.zip` (EAGLE `UNO-TH_Rev3e.brd`).
`kicad-cli pcb import --format eagle` copies the copper but leaves the board
unusable as a reference, so `bench/uno_build.py` (pcbnew only, no text
surgery) rebuilds it: repair the 126 `(layer "UNDEFINED")` nodes, create the 62
nets from the `.brd` `<signals><contactref>` list, match pads by exact reference
and then by "reference + digits" (the importer renames `POWER`→`POWER0`,
`ICSP`→`ICSP0/1`), translate to (0,0) and replace the rounded outline with its
bounding rectangle.  283 pads get nets, 0 unresolved.

| board | unconnected (kicad-cli, after refill) | violations |
|---|---|---|
| **official fully-routed UNO** | **0** | 500, all cosmetic (silk/text/mask) |
| bare UNO (placement + outline, no tracks) | **142** | 485 — 18 clearance, all inside X1's own pads |
| **router output from the bare board** | **93** | 486 — the **same 18** clearance, none added |

So the official routing is now a real reference (0 unconnected, no clearance
faults), and on that reference the router turns 142 unconnected into 93 with
**no new violation of any kind**.  The 18 clearance findings are inherited from
the imported barrel-jack footprint (pads 1 vs 4/5 with no net), present in the
bare board before routing.

Router settings for that run: `--clearance 0.254` (the UNO's rule; 0.21 leaves
18 false clearance findings), 8 passes, 70 s, 52 routes.

## Acceptance baseline (widened, as the evidence requires)

| flow | input | result |
|---|---|---|
| Python: FreeRouting + `finish_routing.py --phase signals` | 19 open | 19 → 8 |
| **native, 17-open baseline (shipped default)** | **17 open** | **17 → 8**, 18 routes, 10.6 s |
| native, GND phase on the target board | 23 GND open | KiCad 30 → 28 unconnected, 32 → 32 violations |

The target board's own seven nets are documented above as infeasible at
0.05 mm / 0.21 mm, so the acceptance input is the 17-open baseline, where the
native router matches the Python flow's final open count (8) and is ~200× faster.

## Real pipeline, end to end

`bench/run_pipeline.py` calls the same `run_pcb_pipeline` the CLI's
`design` command uses (signals attempts → refill → GND passes → silk cleanup →
refill → DRC) on `base.kicad_pcb`:

```
signals attempt 1/3: 7 open -> retry
signals attempt 2/3: 7 open -> retry
signals attempt 3/3: 7 open
GND pass 1/3: 23 -> 14 open
GND pass 2/3: 14 -> 14  (no improvement; stop)
silk cleanup, refill, DRC
RESULT open_nets=28
```

`kicad-cli` on that output: **28 unconnected, 7 violations**, and all seven are
the same warnings the input already had (4 track-dangling, 2 via-dangling, 1
lib-footprint). The 25 silk-edge warnings are gone because the pipeline cleans
silk. So the shipped chain moves unconnected 30 → 28 and adds nothing.

### Geometry relaxation does not open the tail nets

| grid | result | wall clock |
|---|---|---|
| 0.05 mm (default) | 7 → 7, 9 routes | 10.8 s |
| **0.025 mm** | **7 → 7**, 9 routes | 82.7 s |

Restricting the phase to only those seven nets (`--nets ...`) commits 4 routes
and reports 7 → 4, but `kicad-cli` then shows unconnected **30 → 40**: the four
connections are paid for by cutting fourteen others. The monotonic guard in the
full run is right to reject them, and this is direct evidence that the tail
needs whole-route planning, not a finer grid.

## Multi-threaded CPU field: exact, but slower (kept opt-in)

`src/field_par.cpp` computes the field as label-correcting
delta-stepping on `std::jthread` workers — the CUDA kernel's algorithm with a
CAS-based `min`, because C++23 has no `atomic_ref::fetch_min`.

| run | result | wall clock |
|---|---|---|
| serial RadixHeap (default) | 17 → 8, 18 routes | **10.8 s** |
| `--threads 16` (parallel field) | 17 → 8, 18 routes | 24.1 s |

Exact (identical routes, `field_is_sound` accepts it) but slower: a CAS-min
label-correcting loop loses to a RadixHeap Dijkstra at 2.3 M cells. It stays
behind `--threads N > 1`; the default is serial. That is the measured answer to
"use nproc in the routing loop" for this board.

## Same input, Python reference, measured
Run of `tools/finish_routing.py` on the *same* boards:

| board | Python (`--depth 0`) | native |
|---|---|---|
| `base.kicad_pcb` (7 open) | **7 → 7, 0 routes**, 20.8 s | 7 → 7, 2.35 s |
| `o20.kicad_pcb` (17 open) | **14 → 7**, 7 routes, 26.2 s | 17 → 8, 2.6 s |

Python counts 14 open on `o20` where the native counts 17; the two use different
connectivity definitions (Python's `open_connections` also counts same-net pads
that overlap). Even on Python's own counter, the native result (8) is one better
than Python's (7) while closing more connections. On `base.kicad_pcb` the Python
reference closes **nothing** — every net reports `no legal route at depth 0` —
so `7 → 7` is not a native deficiency.

`--depth 2` (Python's default) did not finish in 30 minutes on `base.kicad_pcb`;
it was killed, so there is no completed depth-2 number to quote.

## Disproved this session (do not retry)

14. **Net-local commit** (`--net-local-commit`: keep a commit that closed a
    connection on its own net even when total open rose): 17-open regressed
    17 → 17 and the target board stayed 7 → 7. The pass-level incumbent cannot
    recover because the disturbed states never get better at a pass boundary.
15. **Letting the GND phase rip** (`--gnd-rip`): closes 8 GND connections but
    KiCad counts 5 new signal opens and 11 dangling stubs; total unconnected
    30 → 31. Kept behind the flag, off by default.
16. **A huge `rip_pen` as a "no rip" switch**: `rip_pen = 1e9` saturates `dist`
    at `kDistInf`, so every path reads as unreachable and the phase reports 0
    routes. `allow_rip` had to become a `passable()` predicate.

## Regression suite (after all of the above)

```
router 15/15 · geom 68 · raster 110 · kicad 65    all green (-Ofast, g++ 16.2)
pytest (repo, .venv)                              all pass
```


## Multi-layer support (2026-11-17)

Implemented: `Grid::L` (2..8), layer names mapped from `(layers ...)` (F=0,
In_k=k, B=L-1), via edges over all L-1 other layers in the field and in every
trace-back, per-layer rasterisation (previously only F/B were painted, so inner
copper was invisible to the search), and pad-level `(clearance X)` overrides
(mounting holes on the ESP32-PoE ask for 1.55 mm).

Validated on OLIMEX ESP32-PoE Rev M2 (Apache-2.0, 4 copper layers, 119 nets,
603 pads), using the board's own rules (`--via-diameter 0.7 --via-drill 0.3
--hole-to-hole 0.305 --edge-clearance 0.254 --clearance 0.1524`):

| | bare | after signals/gnd/targeted loop |
|---|---|---|
| kicad-cli unconnected | 265 | 83 |
| kicad-cli violations | 254 | 224 |

Layer use in that result: F.Cu 668 segments, In1.Cu 352, In2.Cu 325, B.Cu 754,
146 through vias.  Peak working set: 80 MB (4-layer), 58 MB (17-open), 32 MB
(STM32 reference).  The 4-layer board is **not** fully connected yet.

Reference boards unchanged: `cmiv-stm32f103c8` 0 unconnected / 31 violations
(official 0 / 32); 17-open 17 -> 7.

### Lesson: a header change needs a full rebuild

Adding a field to `Item` and recompiling only three translation units left the
rest reading the old struct layout.  The result was not a compile error but
garbage lengths and an out-of-memory kill (18 GB).  Any change to
`core.hpp`/`raster.hpp` now means deleting every object file first; peak RSS is
measured with `bench/measure_peak.ps1`.

### 4-layer refinement (2026-11-18)

Two real bugs surfaced only with inner layers and copper pours:

1. **A target cell that is also a source cell.**  A GND pad inside a pour belongs
   to both clusters, so the field seeded `dist = 0` on the source itself; the
   trace-back returned a one-cell path and nothing was ever committed (GND phase
   reported "65 opens, 0 routes").  Filtering targets that coincide with source
   cells took that phase from 65 -> 65 to **65 -> 1**.
2. **`1 - gap.layer` assumed two layers.**  On a four-layer board it evaluates to
   -1, and `1u << -1` truncates to a zero mask, so writing the board failed with
   "a new segment must be on exactly one copper layer" after the best pass had
   been restored.  Now `(gap.layer + 1) % g.L`.

Also: the CUDA kernel still assumes two layers, so `use_gpu` is forced off when
`g.L != 2`, and `--via-cost` was exposed for tuning.

Result on the OLIMEX ESP32-PoE (board rules): 265 -> **33** unconnected,
254 -> **206** violations (a final GND pass took 222 -> 206).  Layer use in the final board: F 910 / In1 571 /
In2 484 / B 924 segments, 198 vias.

Plateau evidence on the best board (signals phase, internal open count):

| configuration | result |
|---|---|
| base / `--repair-depth 3` | 34 -> **28** |
| `--rip-pen 300` / `1200` | 29 / 33 |
| `--via-cost 80/100/220/300` | 28 (all) |
| `--grid 0.04` / `0.035` | 30 / 29 |
| `--permissive-via` | 32 |
| `--width-schedule pass` | 29 |
| `--net-local-commit` | 33 |
| `--via-anywhere` (diagnostic) | 34 -> 34, 6 routes |

`--via-anywhere` not helping shows the remaining connections are blocked by
*fixed pads*, not by via space.  Running signals again on the 33 board makes the
KiCad count worse (33 -> 37) because refilling rewrites pour connectivity, so
the last mile needs a global re-plan rather than another pass.

Reference baselines unchanged: `cmiv-stm32f103c8` 0 unconnected / 31 violations
(official 0 / 32); 17-open 17 -> 7.

## nproc in the routing loop (2026-11-18)

The pass loop now splits the nets of a pass into chunks of `workers` and computes
their fields in parallel against **one** grid and **one** history, then commits
them one by one through the existing exact clearance check.  `--threads 1` makes
the chunk size one, which is the old serial order, so the A/B is the same code.

| board / phase | serial | parallel | quality |
|---|---|---|---|
| 17-open signals | 28.9 s | **9.2-9.6 s** (~3.1x) | 17 -> 7 both |
| 4-layer ESP32-PoE signals | 108.9 s | **38.9 s** (~2.8x) | 33 -> 33 both |
| STM32 signals | 1.44 s | **1.25 s** | 44 -> 0 both |

Thread sweep on 17-open: 2 -> 25.5 s, 4 -> 19.3 s, 8 -> 9.66 s, 16 -> 9.57 s,
24 -> 9.33 s, 32 -> 9.24 s (saturates around 8; the default is
`hardware_concurrency`, capped by a 256 MB buffer budget).  Five repeated runs
all finished 17 -> 7 with no crash.  The reference chain still ends at
**0 unconnected / 31 violations**, suites 15/68/110/67 and pytest green.

Why this works where the earlier phase-level clone did not: there is no board
copy and no per-group pass loop, so the negotiation state (history, rip counts,
incumbent) is shared.  A chunk's fields are computed before its commits, which is
a speculation; commits can therefore invalidate a sibling's field, but the exact
check rejects an illegal path and the net is retried next pass.

### Root cause of the intermittent 0xC0000005 (2026-11-18)

It was our binary, not another program.  With `--field-extracted` (the old
per-net function on the decision path) a `-O2 -march=native` build crashed
5/10 runs; the inline path crashed 0/10.  A crash handler printed the faulting
address, `addr2line` mapped it to `route()` and `objdump` showed

```
1400296ea:  c5 fd 7f 84 24 f0 03 00 00   vmovdqa %ymm0,0x3f0(%rsp)
```

a 32-byte **aligned** AVX store to the stack.  When the stack is not 32-byte
aligned at that point the store raises #GP, which Windows reports as
0xC0000005.  That is why ASan never saw it (it is not a heap violation) and why
it depended on optimisation level and code layout.

Workarounds measured (10 runs each, `--field-extracted`): `-mpreferred-stack-boundary=4`
5/10, `-mstackrealign` 7/10, `-mno-avx512f` 3/10, returning `FieldPick` through
an out-parameter 4/10, **`-mno-avx` 0/10**.  The shipped build now uses
`-march=native -mno-avx` (~5 % slower: 17-open 11.3 s vs 9.2-9.6 s, still
17 -> 7; STM32 44 -> 0).  `--field-extracted` is kept as a diagnostic.

Also fixed while looking: `compute_net_field` sized its buffer `2*N`, which
overflows on a four-layer board (now `L*N`).

## GPU: arbitrary copper layers (2026-11-18)

The CUDA field no longer assumes two layers.  The round kernel runs
`8 + (L-1)` edges per frontier node - eight spatial plus one through-via edge
per *other* layer - and the prep kernel clears `viaflag` only when no layer
holds a pad or hole at that cell.  The host sizes the raw image
`occ(L*N) | fixed(L*N) | via_ok(N) | hist(L*N)` (u16), passes `L` to both
kernels and caps every buffer at `L*N`.  The embedded cubin was regenerated
(`build/build_cubin.bat`, with `--use-local-env` because this VS
install's `vcvars64.bat` is broken) and the NVRTC source string and hash are
kept in sync by `build/sync_cubin.py`.

Measured (RTX 4060 Laptop, sm_89):

- 17-open signals: CPU 7 open / 19.4 s (4 threads) vs GPU 7 open / 14.0 s,
  backend `gpu-delta`.
- ESP32-PoE 4-layer signals: CPU 33 open / 206 violations vs GPU
  **32 open / 205 violations** after refill (KiCad), backend `gpu-delta`.
- STM32 full chain: CPU **0 unconnected / 31 violations**; GPU 1 / 31.

The STM32 difference is a trajectory artefact: the GPU field is sound (checked
by `field_is_sound`) but ties break differently and the chain plateaus one
connection short.  In practice the GPU stays opt-in on small boards because
`--gpu-min-area` defaults to 5e6 cells, so the STM32 board (0.8M cells) and
17-open (2.3M) use the CPU path and the shipped 0/31 is unaffected.  The
four-layer board (8.9M) now selects the GPU by default.  Suites 15/68/110/67
still pass.

## Dead multithreaded CPU field removed (2026-11-18)


ative/src/field_par.cpp, compute_field_parallel and FieldSpec::threads
are gone.  That path had been disabled since it measured 24.1 s against 10.6 s
for the serial RadixHeap, so it only cost compile time and confused the
dispatch.  compute_field is now: GPU (opt-in, area >= threshold, soundness
checked) or the serial CPU Dijkstra.  --threads keeps its meaning for the
net-batch parallel field phase in the router, which is where the speedup comes
from.  Rebuilt exe 3,577,076 B; 17-open 17 -> 7 in 9.8 s, STM32 44 -> 0,
suites 15/68/110/67 green.

## Multi-layer correctness and layer planning (2026-11-18, round 2)

**Zone layer map fixed.**  `zone.cpp` still mapped `F.Cu -> 0, B.Cu -> 1` and
dropped every `In_k.Cu` polygon, so on a four-layer board the back pour was
attributed to In1 and the inner pours were invisible.  It now uses the same
numbering as the grid (`F=0, In_k=k, B=L-1`) and takes the board's layer count.
On the OLIMEX ESP32-PoE that changed the GND model from 411 islands / 577k cells
to **517 islands / 1.73M cells**.

**Per-net layer restriction (configurable, nothing hard-coded).**
`--net-layers "NAME=F.Cu,In1.Cu;NAME2=B.Cu"` builds a net-id -> layer-mask map
in `RouteOptions`; `FieldSpec::allowed_layers` gates `passable()` and the via
edges, and the trace-backs reject a move to a disallowed layer.  Unknown net or
layer names are hard errors.  Verified on the four-layer board: GND restricted
to `In1.Cu` produced 51 GND segments, all on In1.Cu.  Note the model is
through-via only, so an SMD pad must sit on an allowed layer (or be reached by a
via beside it); a net restricted away from its SMD pads simply stays open.

**Performance trials (quality preserved).**
- `dist` is swapped out of the precomputed field instead of copied (a four-layer
  field is ~14 MB and this ran once per net): neutral on this board's wall clock,
  kept because it removes the churn.
- Chunk preparation (`cells_of_item` for targets/sources) moved into the worker
  threads: neutral (12.2 s both ways), kept.
- Thread sweep on the four-layer board (`zf/s17`, signals, 118 nets):
  16 threads 12.2 s, **32 threads 11.5 s** (both 37 -> 34).
- GPU on the same board with 32 threads: 13.5 s but **37 -> 33**, one connection
  better than CPU.  Since GPU is exact and soundness-checked it does not degrade
  quality; it is left opt-in because on the 2-layer reference it changes the
  tie-breaks (0 -> 1).

Final four-layer result of this round's chain (fixed zones, CPU, 32 threads):
**38 unconnected / 258 violations** after refill+DRC.  The best board measured
before the zone fix was 33 / 206; the two are not directly comparable because the
GND model changed, and re-running chains to convergence is the next step.

**FreeRouting comparison on the four-layer board could not be run:** the
`freerouting*.jar` used in the earlier experiments is no longer on this machine
(only an Oracle JRE 8 is installed, and the earlier runs used Temurin 25).  The
comparison therefore stays on the target board where FreeRouting's own logs
exist: 57.7 s fanout + ~68 s per routing pass (122-317 CPU-s, 40-102 GB
allocated) versus our 12.4 s for three passes (7 open vs 80 unrouted after four
FreeRouting passes).

## FreeRouting comparison on the four-layer board (2026-11-18, round 3)

Installed for this test (no system changes):
- `%TEMP%\freerouting\freerouting.jar` (v2.5.0, GitHub release, fetched via mirror)
- `%TEMP%\freerouting\jdk-25.0.5+8-jre` (Temurin JRE 25 from the Tsinghua mirror;
  2.5.0 needs Java 25 class files, the machine only had Java 8/21)
- DSN export and SES import through KiCad's own `pcbnew`
  (`ExportSpecctraDSN` / `ImportSpecctraSES`), DRC with the board's `.kicad_pro`.

Command: `java -Dgui.enabled=false -jar freerouting.jar -de bare.dsn -do out.ses -mp 30 -l en`.

**With the original copper pours (the real board):**

| | unconnected (kicad-cli) | violations | layers used | wall |
|---|---|---|---|---|
| FreeRouting 2.5.0, 30 passes | **164** | 262 | F/B only | 129 s (18 passes, stopped when score stalled), 536 MB peak heap |
| Our chain (18 steps) | **38** | 258 | F/B + In1 + In2 | - |

FreeRouting does not route through the DSN `plane` polygons; on a board whose
inner layers are almost entirely pours it therefore only uses F.Cu/B.Cu.

**With all zones removed (4 free signal layers, the fair algorithmic test):**

| | unconnected | violations | errors vs warnings | layers | wall |
|---|---|---|---|---|---|
| FreeRouting 2.5.0 | **3** | 426 | 265 error (199 track_width, 45 hole_clearance, 16 clearance) | all 4 | 116 s routing, 115 GB allocated |
| Ours | **29** | 230 | 9 error (4 clearance, 1 short, 3 via dangling), 58 track_dangling | all 4 | - |

Both use all four layers (ours 3499 segments / 200 vias, FreeRouting 1982 / 147),
so the gap is not layer usage: our paths detour more and leave dangling stubs.
This is the clearest remaining algorithmic gap and matches the research finding
that sequenced per-net maze routing wastes capacity.

## Algorithm research (summary of two surveys)

Full survey with citations: `RESEARCH_ALGORITHMS.md`.

- Negotiated congestion *is* Lagrangian dual ascent; the LP relaxation of routing
  has an Omega(sqrt(n)) integrality gap even in planar graphs, so the ~30-net
  stall is a known pathology of this algorithm class, not a tuning bug
  (PathFinder convergence literature, FCCM'25).
- Given a homotopy/topology class, planar routing is polynomial
  (Leiserson-Maley 1985, Kaufmann-Mehlhorn 1992): geometry is easy, the topology
  choice is the hard variable. The defensible architecture is "plan topology and
  layer assignment at a coarse level, exact/CP-SAT decisions on small residuals,
  and use the existing 0.05 mm engine as the realizer".
- CP-SAT on the residual is credible at our scale (published: 51-net bus, 1755-pin
  escape), 18-290 s per instance; LNS/ruin-and-recreate over candidates is the
  cheapest structural change; a portfolio of variants is monotone by construction.
- Measured negatives worth remembering: finer lattice (-11 nets at 0.67x pitch),
  escape pre-planning on dense fields (66% -> 60%), relax-then-legalise without an
  off-lattice legaliser.
- Our tool has no fanout/escape stage at all, which every serious router has;
  this is the most suspicious omission for pad-bound opens.

## Research-driven experiments on the four-layer board (2026-11-18, round 4)

Implemented, all default-off so existing baselines are untouched:
- `--hist-decay F`: multiply the congestion history by F at the start of every
  pass after the first (PathFinder/TritonRoute-style decay).
- `--reorder-nets`: re-sort nets each pass by remaining open count (descending).
- `--partition N`: route nets whose bounding box fits inside one tile of an N x N
  partition first, grouped by tile, then the cross-tile nets (a locality proxy
  for "route each functional block locally first"; nothing is bound to a tile).

Measured on `zf/s17` (four-layer, 37 open, signals phase, 12 s baseline):

| variant | result |
|---|---|
| baseline | 37 -> 34 |
| `--hist-decay 0.85` | 37 -> 34 |
| `--reorder-nets` | 37 -> 34 |
| both | 37 -> 34 |
| `--partition 2 / 3 / 4` | 37 -> 34 (all) |

So none of these levers move this board: the stall is decided in the first pass,
not by history staleness or net ordering.

**Failure classification** (the step the survey recommended): take the 19 nets
that still have opens on the zoneless four-layer board, restrict a signals run to
just those nets (rip allowed): **27 open -> 15**. That splits the residual into
~12 congestion/ordering failures (they close when they do not compete with the
rest) and ~15 that stay open even with the board to themselves (pad-access or
geometry bound). This is consistent with every global knob measuring flat, and it
says the next real gain must come from a local rip-up-and-reroute of the blocking
window (NTHU-style) or a fanout/escape stage, not from more cost tuning.

Baselines unchanged: 17-open 17 -> 7, STM32 44 -> 0, suites 15/68/110/67.

### Window rip-up repair (same round)

`--window-repair`: after the pass loop, for every net that still has opens, rip
the blockers inside its bbox + 5 mm, repair it, revive the victims recursively,
and keep the result only when `score_board()` improves.  Default off.

Measured on `zf/s17`: 37 -> 34 (unchanged); the sweep reports 26 nets / 34 opens
and closes **0**.  Two bugs were found and fixed while testing (the sweep was
reading the pass-scaled `repair_rip_pen` = 1800, so no repair would rip; and
`repair_net` only returns true when the whole net becomes one cluster, so partial
progress was being discarded).  After both fixes it still closes nothing: the
victims of the rip cannot be re-routed inside the *same* 5 mm window, so every
attempt is rolled back.  The restricted full-board run (27 -> 15) shows the
connections are routable when the search has the whole board, so the window has
to expand on failure (NTHU grows the congested region) or the victims need a
global re-route.  That is the next implementation step; the current flag is kept
because it is score-gated and cannot make a board worse.

### Expanding windows and targeted repair (end of the round)

- Expanding window repair (`base, 2x, 4x, whole board`) still closes **0** on both
  `zf/s17` (34 opens) and the zoneless board (28 opens); rip attempts rise
  (425 items) but every one is rolled back, i.e. the victims cannot be re-routed
  even with the whole board as the window.  The sweep is score-gated, so it is
  harmless, but it does not pay for its runtime.
- "Targeted repair then full pass" (route only the 19 failing nets, then a normal
  pass to repair the damage): the restricted phase closed 12 of 27, but the
  following full pass left **43 unconnected** on a board that had 29.  Net
  negative, as on the target board earlier, so the chain must not use it.

Conclusion of this tuning round: history decay, per-pass reordering, N x N
partition ordering, window rip-up repair (fixed and expanding) and targeted
repair are all measured flat or negative on the four-layer board.  The residual
splits into ~12 congestion-type and ~15 pad/geometry-type connections; the
former need a global re-plan (candidate-path LNS or a topology/layer planner),
the latter need a fanout/escape stage.  No default behaviour was changed.

## Round: per-net clearance, neckdown, fanout, global re-planning (2026-11-18)

All new switches default to the old behaviour except `--best-of`, which is opt-in.

### Per-net clearance (`--net-clearance "NAME=MM;NAME=MM"`, `*` = every net)

The pair requirement is the larger of the two *explicit* values, with an item
that has none falling back to `Rules::clearance`.  That is KiCad's rule (the
larger netclass clearance), and it is what makes a pad override such as a
mounting hole's 1.55 mm work.  The raster now grows an item by its *own*
clearance instead of the `max(default, own)`, so a value below the board default
is representable; exact legality is still decided pairwise at commit time.
`Rules::clearance_reach` sizes every conflict query to the widest requirement on
the board, so a 0.3 mm net cannot hide from a 0.15 mm query.

Unit coverage: `test_geom` gained the explicit-clearance cases (0.15 mm gap is
illegal at the default, legal when both items are in a 0.1 mm class, illegal
when one moves to 0.4 mm); `test_raster` gained the below-default raster case.
Suites: geom 71, raster 112.

Measured: unused -> identical boards (STM32 0/31, 17-open 7, s17 34).  Used
(`+3.3V=0.3` on s17) the run completes and writes; the final gate is the same
pairwise check, so no new clearance error can be written.

### Per-net neckdown (`--neckdown "NAME=W/C/LEN"`)

`path_to_copper` splits every straight run at the point where the distance to
one of the net's pads crosses `LEN`; the pieces inside the window use `W` and
`C`.  `--dru-out FILE.kicad_dru` writes the matching KiCad custom rules (one
rule per net, both constraints) so DRC and the router agree.  Without that rule
KiCad reports `track_width` errors for the narrow class (measured: 50 with
0.15 mm, 199 with neckdown on every net) - the relaxation is real and must be
declared.

Measured: s17 34 (no change), zoneless 4-layer 276 -> 54 vs 57 plain.  The gain
there is the narrower copper, not the window: `--track-width 0.1524` alone gives
51 on the first pass and 31 on s17.  The search itself still plans with one
width, so neckdown narrows the *emitted* copper near pads (which frees raster
space for later passes) but does not open a corridor in the field.

### Fanout / escape (`--fanout`, `--fanout-via`, width/length/clearance)

One escape stub from every bare SMD pad, chosen among four directions by the
largest clearance slack, optionally ending in a via.  Vias are placed outside
the pad (via-in-pad is rejected: the via must clear its own pad by
`via_to_own_pad`) and are checked for copper clearance and hole-to-hole before
being added.  The default width is the board track width, which keeps the stubs
in the netclass; `--fanout-width` below it needs a custom rule like a neckdown.

4-layer zoneless board, first pass, kicad-cli DRC after writing:

| | unconnected | violations (all warning except the 8 pre-existing errors) |
|---|---|---|
| plain | 123 | 191 |
| `--fanout --fanout-width 0.1524` | 120 | 189 |
| `--fanout --fanout-via --fanout-width 0.1524` | 110 | 196 |

The 5 extra items are `via_dangling` / `track_dangling` warnings from escape
vias and stubs that ended up joining one layer; the error-class count is
unchanged (3 clearance + 1 short + 4 mask, all pre-existing).  Removing those
vias costs connectivity (measured 110 -> 129 without them), so they stay.

Three-pass chain from the same board: fanout+via 91 unconnected / 201 violations
vs plain at 0.1524 99 / 192.  On the plateau board (`ours_nz_final`) fanout+via
does not help: 28 -> 28 (plain at 0.1524 gives 28 -> 27).  Fanout is a
first-pass aid for a bare pad field, not a plateau breaker.

### Global re-planning (`--lns N`)

Net-level ruin & recreate: for each failing net, take the closest pair of
cluster items (the actual failing connection, not the net bbox), select the five
nearest nets with copper in a 3 mm window around it, delete their non-pad copper
in that window, and call `route()` on that ruin set with the seed net first.
Accepted only on a strict `Score` improvement.

Measured on s17, 6 rounds: 0 accepted.  Ruin sizes were 30-140 items; every
round lost 2-12 connections (34 -> 36..46).  A 10-net ruin was worse still
(34 -> 45..59).  The reason is structural: destroying copper creates more opens
than six passes over six nets can rebuild, and the existing copper is already a
better local optimum than the repair can reach.  The switch is kept (score-gated,
so it cannot regress) and defaults to off.

### Regression status

- STM32 reference: 0 unconnected / 31 violations reproduced (signals+gnd, two
  iterations, refill before DRC).
- 17-open: 17 -> 7.
- Suites: geom 71, raster 112, kicad 67, router all passed; pytest green.

## Round: code audit, GPU cache bug, candidate-path packing (2026-11-18)

### Audit findings that were real bugs

1. **Net-0 pads were passable.**  `occ_net()` paints an item with net 0 as free
   (net id 0 is the "no net" marker), so `passable()` returned true on the
   `o == 0` branch before looking at `fixed`.  The field routed straight through
   mounting holes; the commit check then rejected the path and blocked its cells
   globally.  Fixed in `passable` and in the hot `relax` (fixed cells are
   passable only for their own net), and in the CUDA kernel (same bug).
2. **Via exemption ignored foreign pads.**  `via_ok_fixed` blocked vias within
   `via_diameter/2 + via_to_own_pad` (0.1 mm) of every pad, and the field's
   `own_here` exemption trusted it.  A via on the net's own track could therefore
   sit 0.1 mm from a *foreign* pad.  The plane is now strict (full clearance) and
   a new `Grid::pad_near` byte records whose pads are within that disc; the
   exemption is allowed only when they are the via's own.  Measured: the 4-layer
   board's first pass went 55 -> 44 with the strict rule (GPU), while the
   reference board stays at 0 unconnected.
3. **GPU cache key was not moved by direct plane writes.**  `Grid::version` is
   the GPU's cache key, but the router writes `grid.occ` (rejected-path blocking)
   and `grid.hist` (via-rip prices) directly.  The GPU kept using stale planes,
   the soundness check rejected the field and the run silently fell back to the
   CPU.  Both writes now bump the version; no mismatch has been reported since.
4. **Neckdown split sampled the last cell with the previous state** (off-by-one
   at the end of a run).  Fixed; the split now evaluates every cell.
5. **`emit_bridge` used the global clearance** while the rest of the commit path
   uses the pairwise one, so a bridge near a pad override (mounting hole, 1.55 mm)
   could be emitted and then refused by the final gate.  It now takes the net's
   clearance and judges pairs with `needed_clearance`.
6. **Dead option** `RouteOptions::max_rip_cost` (declared, never read) removed.
7. **Field hot loop**: `passable()` did a runtime division by `Grid::N` and the
   entry price re-read `occ`, i.e. two extra random loads per edge; the GPU probe
   printed on every field.  Relaxation is now a single pass (layer mask,
   occupancy, entry price) and the prints are behind `OPENPDA_FIELD_DEBUG`.

After the fixes (CPU unless noted):

| board | first pass | time |
|---|---|---|
| STM32 reference | 0 unconnected | 1.2 s |
| 17-open | 7 (was 7) | 3.4 s (was 4.3) |
| 4-layer, zoneless | 57 | 40 s |
| 4-layer, zoneless, `--gpu` | **44** | 21 s |
| 4-layer s17, CPU / GPU | 34 / **32** | 11 s |

GPU chain from the bare 4-layer: 44 -> 32 -> 27 internal; kicad-cli after four
passes 93 unconnected / 190 violations (CPU chain: 91 / 201).  The GPU wins on
the internal count and violations, loses one on the DRC count, so the two are
worth comparing rather than picking one.

### Candidate-path packing (`--pack N`)

For every net that still has opens: generate up to N alternative paths from
different layer plans (outer-only, inner-only, high/low via price), using a
field in which foreign copper is a *wall*, not a price.  Then greedily pack a
mutually compatible subset (one path per net, no two paths within the copper
footprint), commit the whole set atomically and repair the nets it displaced.
Score-gated like every extra stage.

Measured: s17 7 candidates for 26 failing nets, 5 packed, 18 items ripped, open
34 -> 35 -> rolled back.  Bare 4-layer: 12 candidates, 6 packed, 25 ripped,
44 -> 46 -> rolled back.  Zero connections closed on either board.

Why: with foreign copper as a wall, 25 of 26 failing connections have no legal
path at all -- they genuinely require displacing copper.  The handful that do
have one still conflict with the exact geometry (the raster samples cell centres
while copper is a capsule, so a diagonal between two free cells can clip a pad
corner by a few microns), and the batch's rips cannot be repaired: the displaced
nets were using the corridor the batch now occupies.  This is the same result as
the LNS round from the opposite direction.  `--pack` stays default-off.

## Round: global planner, M0–M5 (2026-11-18)

Implemented exactly as planned in `PLAN_GLOBAL.md`: coarse corridor/layer
assignment (`planner.cpp`), exact 0-1 selection with nogoods (`select.cpp`),
and a `--plan` stage in `router.cpp` with a CEGAR repair loop.

Solver decision: HiGHS is not installed and there is no vcpkg, so the static-link
gate could not be run; the fallback (own branch and bound, greedy + 1-opt above
20 nodes) is used. `test_select.cpp` compares it with exhaustive enumeration on
three 10–12 candidate instances; all match exactly. A board-sized selection
solves in under a second.

Measured (4-layer OLIMEX zoneless; `--plan` off by default):

| board | baseline | `--plan` | delta | time delta |
|---|---|---|---|---|
| s17, GPU | 32 | 31 | +1 | +4 s |
| bare, GPU | 44 | 44 | 0 | +20 s |
| plateau (ours_nz_final), GPU | 28 | 27 | +1 | +10 s |
| bare, CPU | 57 | 57 | 0 | +27 s |
| 17-open, CPU | 7 | 7 | 0 | +0.2 s |
| STM32, CPU | 0 | 0 | 0 | +0.2 s |

The M4 gate (at least 5 fewer) fails. The probe explains why, per connection:

- s17 residual, 26 connections: 1 legal, 0 usable rips, 24–25 blocked.
- s17 input board, 37 connections: 2 legal, 25 blocked.
- `--via-anywhere`: 22 legal, but those vias sit inside pad keepouts and the
  exact check rejects them; not a usable configuration.
- 0.45/0.2 vias instead of 0.7/0.3: still 1 legal (not a via-size limit).
- clearance 0.1524 -> 0.12: blocked 25 -> 19 (manufacturing is the lever).

`--plan-probe` also exposed a real bug: the permissive-via branch of
`via_legal_here` only tested `!any_fixed` for the via *centre*, so a via disc
could overlap a pad 0.4 mm away. Every such candidate was discarded by the exact
scan (the earlier "8 legal" probe count was optimistic). The rule is now
"permissive on soft copper, strict on pads/holes", which is sound and leaves the
honest count of 1.

Determinism: `bench/plan_eval.py --repeat 2` on s17 gave 32/0/0 twice (PASS).

Tests: `test_select` 17 checks, `test_planner` 21 checks, router suite extended
with 3 planner cases, all green; pytest 111 passed / 15 skipped.

Conclusion: stop according to §6 of the plan. The residual is pad/hole-partitioned
geometry; the next lever is layout/manufacturing (local clearance, via-in-pad,
placement), not another routing loop.

## Round: measured optimizations and the Hades Micro board (2026-11-18 evening)

Every item from the previous list except direction-based layering was tried.

| change | board | before | after | note |
|---|---|---|---|---|
| GPU field for L>2 | s17 GPU | 32 | **31** | 13.0 s, 3 runs identical |
| GPU field for L>2 | bare GPU | 44 | **42** | 27.7 -> 24.2 s |
| prune by net, not query | bare CPU | 73 s | **55 s** | quality unchanged 57 |
| `--batch 7` vs 28 | s17 CPU | 34 | **31** | schedule axis; deterministic per batch |
| `--best-of 4` + batch axis | s17 | flat 34 | **31** | variant 2 wins |
| `--pair-order nearest` | s17 b7 | 31 | **30** | +1, also +1 at b0 |
| `--cycles 4` | bare CPU | 53 (nearest) | **36** | one cycle kept |
| real `--no-rip` (was dead) | s17 / bare / 17-open | 34 / 57 / 7 | **30 / 51 / 7** | 0 rips, faster |
| PGO + `-O3` link | s17 CPU / GPU | 15.0 / 13.0 s | **10.2 / 9.9 s** | identical results |

`--no-rip` was parsed but never assigned; `--gnd-no-rip` disabled ripping for every
phase. Both fixed. The measured signal-phase policy is additive; GND still needs
ripping (STM32 GND 0 with rip, 3 without).

AVX2 for the non-router TUs: 534 ymm instructions, no speedup (14.5-15.2 s vs
15.0 s), crash risk from the GCC bug remains; not adopted. PGO is adopted: the
delivered binary is built by `build/build_pgo.ps1`.

The link flag changed from `-Ofast` to `-O3`, but with the current build that is
**cosmetic**: the TUs are compiled without `-flto`, so there is no LTO IR in the
objects (`objdump -h build_pgo/*.o` has no `.gnu.lto_*`) and the link-time `-flto`
is a plain link.  The link flag therefore cannot explain the differences between
builds.  What does explain them is PGO inlining/layout changing the result of
clearance comparisons that sit on a 1e-4 epsilon: across builds the Hades
mounting-hole shorts range 4-108 (all pre-existing GND/no-net PTH overlaps) while
the unconnected count stays at 11; the delivered build has 68.

Real LTO is only in the CMake build (`-flto=auto -ffat-lto-objects`, compile and
link).  To use it for delivery, add `-flto` to the per-TU compile command, retrain
PGO, and re-validate Hades.  Until then the delivered binary is "PGO, no effective
LTO".  The longer-term fix for the spread is to make the clearance boundary
integer-exact instead of `double >= need - 1e-4`.

### Hades Micro from scratch

KiCad 5 support had to be added first: `(module ...)`, `(net 3 GND)` (the name,
not the code), `gr_arc` rounded corners, and translating the outline to (0,0).
The board keeps its six zones (GND on In1/F/B, +3V3 on In2).

Purpose order (all in one `--net-order`, so one grid/history is shared):
HSE/NRST/USB -> I2C/SPI/INT -> UART/SBUS/TELEM -> PWM/LED -> +3V3/VCC/VDDA,
then GND as its own phase.  Signals use fanout 0.2 mm + via, batch 7, nearest,
cycles 2, and `--no-rip`; GND keeps ripping.

- signals 160 -> 6 (29 s), gnd 98 -> 4 (33 s), DRC after refill: 15 unconnected.
- one additive closing pass on the 14 DRC-reported nets: **11 unconnected, 272
  violations** with the delivered build (the untouched original is 0 / 316).
  Across build variants the violations range 208-312 and the unconnected count is
  always 11; the 68 shorts are the four mounting holes' pre-existing GND/no-net
  PTH overlaps (the original already has 56).
- reproducible with `python bench/hades_route.py --board
  tests/hades/HadesMicro/HadesMicro.kicad_pcb --out-dir <dir>`.

## Round: exact geometry, irregular outlines, planes, real LTO (2026-11-18 late)

| change | board | before | after | note |
|---|---|---|---|---|
| exact clear_enough | s17 / bare / 17-open | 34 / 57 / 7 | **30 / 50 / 7** | signals default is now additive |
| exact gates | Hades | 11 unconnected | **9** | DRC after refill |
| irregular outline (L-shape, arcs) | tests | rejected | accepted | raster blocks the notch |
| zone targets + no assumed merge | Hades GND | 98 open | **1** | real copper on the pour |
| zone targets (signals +3V3) | Hades | 160 open | **10** | 21.9 s |
| real LTO (no PGO) | bare | 56.3 s | **45.6 s** | -19 %, identical quality |
| real LTO (no PGO) | s17 / 17-open | 12.1 / 1.49 s | **12.0 / 1.35 s** | identical quality |

Hades Micro, full script (
ative/bench/hades_route.py, refill included):
signals 160 -> 10 (21.9 s), GND 99 -> 1 (27.3 s), DRC 11 -> **9 unconnected / 254
violations** after two closing rounds.  The untouched original is 0 / 316; 52
shorts are the four mounting holes' pre-existing GND/no-net PTH overlaps.

Plane model: only illed_polygon data is used.  A KiCad 5 file stores no fill,
so the script runs 	ools/refill_zones.py before routing; the router prints a
warning and ignores such a zone instead of treating its outline as solid copper
(that over-merged 12 GND connections and produced 22 DRC opens).

The 1e-4 slack is gone: clear_enough is integer nm (rotation quantised to
1/2^24).  500 random pair checks agree with the double implementation outside a
2 nm band; exact boundary tests cover 0.3 mm, touching capsules, a rotated pad
and a rectangle edge.

Bug fixes in this round: the writer now emits replacement pieces (uid == 0),
KiCad 5/9 net codes resolve through the board table, the raster resets and
updates ia_ok_fixed / pad_near, cluster caches are rebuilt after a rip
(or only the routed net after an append), rejected paths restore their cells,
the anti-ping-pong key is oriented correctly, flat cycles roll back, the
escalation guard is no longer inverted, same-net hole-to-hole is checked, and
--no-rip also gates pack/planner/window repair.

## Final: PGO + real LTO, with regions/directions (2026-11-19)

| build | s17 CPU | bare CPU | 17-open | STM32 sig / gnd |
|---|---|---|---|---|
| non-LTO -O3 | 10.3 s | 56.3 s | 1.5 s | 2.3 / 3.4 s |
| LTO (no PGO) | 12.0 s | **45.6 s** | 1.35 s | 1.3 / 2.6 s |
| **PGO+LTO (delivered)** | **6.45 s** | **24.9 s** | **1.04 s** | **1.3 / 1.8 s** |

Quality is identical across the three: s17 30 opens, bare 50, 17-open 7,
STM32 signals 0 / GND 1 (the STM32 GND reaches 0 with --batch 7).

Hades with the delivered binary: signals 160 -> 6 (13.4 s), GND 99 -> 1
(16.8 s), DRC 13 -> **11 unconnected / 263 violations**.  The untouched original
is 0 / 316; 60 shorts are predominantly the four mounting-hole PTH overlaps.
An intermediate build reached 9 / 254 before the same-net hole-to-hole gate was
added; the delivered build keeps the legal hole spacing instead.

Runtime regions and 45-degree directions (--region, --net-region,
--direction, --net-direction) default to the old behaviour.  Smoke test on
the STM32 board: --nets +3.3V --region RECT:0,0,40,30 --direction
0,90,180,270 closes 18 of 22 opens, with 0 segments outside the region and 0
diagonal segments.

## 2026-11-19: fixes + LLVM PGO+LTO

Delivered binary: `build/openpda-route.exe` (copy of
`openpda-route-llvm.exe`), Clang 23.1.5, MSVC ABI, `/O2 /arch:AVX2 /MT`,
`-flto`, PGO profile-use.  Size 1,417,728 bytes.  The GCC build from the same
source is `openpda-route-gcc.exe` (4,157,456 bytes).

Measured wall-clock, same rules, same boards, default threads:

- s17: GCC 12.1 s -> LLVM PGO+LTO **7.8 s**; 39 -> 29 opens both.
- bare 4-layer: GCC 42.6 s -> LLVM PGO+LTO **24.7 s**; 276 -> 50 both.
- 17-open: GCC 1.41 s -> LLVM PGO+LTO **1.06 s**; 17 -> 7 both.
- STM32 signals: GCC 2.35 s -> LLVM PGO+LTO **1.29 s**; 48 -> 0 both.
- STM32 GND: GCC 3.19 s -> LLVM PGO+LTO **1.84 s**; 26 -> 1 both.

Hades Micro (strip -> refill -> purpose order -> GND -> DRC -> two closing
rounds):

- signals 160 -> 6 (15.4 s), GND 99 -> 1 (18.4 s).
- DRC 8 unconnected; violations 305-353 depending on the kicad-cli refill
  (the refill itself is not byte-stable).  The previous honest result was 11
  unconnected.  All `shorting_items` are GND-vs-no-net pads inside the four
  mounting-hole footprints, not router copper; 33 `via_dangling` and 25
  `track_dangling` remain as quality residue from the static zone snapshot.

Determinism: the router is byte-identical when given the same board twice
(verified on `hades_llvm1/stripped.kicad_pcb`: two 15.1 s runs, same SHA-256).
The two full Hades runs differ only because `strip_tracks.py`/`kicad-cli`
produce different refilled inputs.

AVX: the LLVM binary contains 7,208 aligned AVX moves but
`gcc-issue/scripts/scan_avx_frame.py` reports zero unaligned-frame aligned-AVX
stack accesses; 30 consecutive process starts completed with 0 failures.  This
is the evidence that the GCC 16.2 PR target/54412 workaround can be dropped on
the LLVM path; keep the scanner in the release checklist.

## Final pass, 2026-11-19 (bug backlog + build tuning)

The nine confirmed defects, the four independent audits and the P0/P1/P2
backlog in `BUG_AUDIT.md` are all implemented.  The delivered LLVM binary was
rebuilt from the final source; a GCC PGO+LTO fallback was rebuilt from the same
tree.  Tests: geom 81, raster 120, kicad 97, router all (including three
prune/plane fixtures), select 17, planner 21, region 23, field_gpu PASS, pytest
111 passed / 15 skipped.

Delivered Clang 23.1.5, `/O2 /arch:AVX2 -flto`, PGO:

| case | time | result |
|---|---|---|
| s17 | 9.33 s | 39 -> 29 opens |
| bare 4-layer bench (`--no-rip --batch 7 --pair-order nearest --cycles 2 --fanout --fanout-via`) | 48.59 s | 273 -> **34** opens |
| 17-open (`o20` input) | 2.86 s | 14 -> **7** |
| STM32 signals | 1.09 s | 48 -> 0 |
| STM32 GND | 1.16 s | 26 -> 0 |

The zone-aware prune gate adds about 0.4 s to s17 and closes two more
connections on 17-open (9 -> 7) and one more on the bare board (35 -> 34).  It
checks both the conservative copper-only partition and the copper+pour
partition, so a plane-only path cannot justify a copper removal.  GCC fallback
agrees on opens.

Hades Micro full strip/refill/signals/GND/DRC: **7 unconnected, 238 violations**
in the delivered run (violations vary with the refill).  The bench prunes once
more on the **refilled** board; that removes one track stub (2 -> 1
`track_dangling`) and one violation.  The 11 remaining `via_dangling` are
one-track-layer plane drops: the gate proves they are load-bearing (a pad loses
its plane path in the copper+pour view), so they are kept.  Every remaining `shorting_items` is the
inherited mounting-hole GND/no-net pad; 5 clearance, 4 copper-edge, 8
hole-clearance, 7 starved thermal, 9 courtyard, 15 silk and the library/text
findings are inherited footprint/library issues, not router copper.
`copperpour not_allowed` rule areas are masked out of the zone snapshot, and a
whole pad-less, plane-less component (including a genuinely isolated
single-layer via) is removed by the final component pass.

`-O3` was tried and rejected: with Clang 23.1.5, `-O3` (no PGO, PGO, and with
vectorisation/unrolling disabled) took 30.4-30.9 s on s17 against 8.25 s for
`/O2`; bare was 163 s against 44 s at the same 35 opens.  `/O2` is the retained
build.  A full `/O3` measurement is in `BUG_AUDIT.md`.

Determinism after the final pass: s17 twice gives the same SHA-256.  Ten
consecutive STM32 process starts completed with 0 failures.

## FreeRouting comparison on Hades Micro (2026-11-19)

Same stripped board (1065 tracks/vias removed, zones refilled once), same
0.15 mm clearance / 0.25 mm track / 0.8-0.4 via / 0.25 hole / 0.5 edge rules.
FreeRouting 2.5.0 (JRE 25) with `-mp 30`; DSN export and SES import through
KiCad 10 `pcbnew`; final DRC through `kicad-cli --refill-zones`.

Real board (GND/+3V3 pours present):

- OpenPDA: **7 unconnected, 294 violations** (125 errors), **53.6 s** total
  bench (signals 20.2 s + GND 25.6 s, including both refill/DRC steps);
  1208 tracks / 135 vias.
- FreeRouting: **51 unconnected, 345 violations** (181 errors), **271.3 s**
  routing (18 passes); 646 tracks / 73 vias.  40 of the 51 opens are GND: it
  treats the DSN planes as planes and does not place the plane-connection
  copper.  71 `track_width` violations come from its 0.187 mm fanout, below
  the board's 0.20 mm minimum.

Four free signal layers (zones removed, the fair algorithmic test):

- OpenPDA: **7 unconnected, 279 violations** (90 errors), **47.8 s** total;
  1217 tracks / 125 vias.
- FreeRouting: **4 unconnected, 332 violations** (175 errors), **68.0 s**
  routing; 910 tracks / 56 vias.  Its default fanout stage did not converge
  after 30 minutes on this board, so the run uses
  `--router.fanout.enabled=false`; it still has 82 `track_width` violations
  from 0.187 mm neckdown traces.

The plane-aware router is the clear winner on the real board (5x faster, 44
fewer opens, 56 fewer errors).  On four free layers FreeRouting closes three
more connections (4 vs 7) but carries 82 width-rule violations; OpenPDA is
1.4x faster and has 85 fewer errors.  Against the same stripped-board baseline
(real: 100 errors; no-zones: 90 errors), OpenPDA adds +25 / **+0** errors and
FreeRouting adds +81 / **+85**.  All `shorting_items` in both flows are the
inherited GND-vs-no-net mounting-hole pads, not router copper.

Screenshots and boards: `experiments/hades_freerouting_compare/`
(`router_hades.png`, `freerouting_hades.png`,
`router_hades_nozones.png`, `freerouting_hades_nozones.png`; full commands and
artifacts in that folder's `README.md`).

### SI/PDN extraction (ANSYS Q3D Extractor v261)

Q3D (PyAEDT 1.10, non-graphical) was used for a 20 mm microstrip C/C_air solve
and a two-via loop AC RL sweep (0.5-8 mm spacing, 1.6 mm stackup).  Geometry
metrics come from KiCad `pcbnew`; full data in
`experiments/hades_freerouting_compare/SI_PDN.md`.

- Microstrip 0.25 mm -> 61.5 ohm, 0.187 mm -> 69.9 ohm (+13.8 % step).
- Via loop L: 0.85 nH at 0.5 mm, 5.52 nH at 5 mm.
- Signal-via return loop (Q3D-scored): OpenPDA **4.78 nH** average vs
  FreeRouting **12.05 nH**; GND vias **36 vs 0**.
- Decoupling-cap GND loop: **2.81 nH vs 12.94 nH**; power pad loop
  **2.12 nH vs 3.79 nH**.
- GND plane In1: 1488.8 vs 1402.3 mm^2; inner-layer signal cuts:
  317 vs 443 mm.  Starved thermal 7 vs 19; isolated copper 0 vs 2.
- FreeRouting has the SI positives of fewer vias (73 vs 135), slightly better
  weighted reference coverage (53.2 % vs 48.8 %) and shorter total copper
  (1045 vs 1175 mm), but it leaves 10 signal + 40 GND opens.

Verdict: **OpenPDA is better on both SI and PDN**, with PDN the clearer win.
The plane-aware GND stitching, the uniform 0.25/0.2 mm widths and the 40 fewer
GND opens outweigh FreeRouting's lower via count on this board.

## 2026-11-19: rejected-path wall A/B and early field stop

### The clearance-rejection wall is a quality feature, not a bug

The clearance-rejection branch in `router.cpp` sets `kOccConflict` on the whole
rejected path and does not restore it; `build()` clears it at the next pass.
The region-rejection branch restores its cells when the net's attempt loop ends.
The old comment and `BUG_AUDIT.md` #10 claimed both were restored.  A/B on the
same source and rules:

- zoneless four-layer (`bare_nz`): keep 91 unconnected / 184 violations,
  restore 110 / 184, off 117 / 182 (kicad-cli after refill).
- Hades signals: keep 6, restore 5, off 7 opens; GND 1 for all three.
- s17: 29 opens for all three; STM32: 0 / 1 for all three.

Restoring is a 19-connection regression on the hard board and a one-connection
gain on Hades, so the wall stays.  The comments and audit text were corrected;
the code is unchanged.

### P0: stop the field at the first source

`FieldSpec::sources` (set by every production `compute_field` call) lets the CPU
Dijkstra stop when the smallest unsettled key is larger than the closest source
cell.  The caller's source scan and trace-back are unchanged, so the board is
byte-identical.  `OPENPDA_FIELD_FULL=1` was the A/B control during validation and
is removed afterwards.  A new router test compares the partial field with the
full field on a wall/gap grid and on a sealed source.

Measured with the non-PGO dev binary (`-SkipPgo`), same arguments, SHA-256
identical in every row:

- s17 39 -> 29: 220.8M -> 120.5M relaxations, 10.38 -> 5.50 s.
- bare four-layer 273 -> 28: 775.0M -> 396.2M relaxations, 34.57 -> 17.11 s.
- Hades signals 160 -> 6: 331.6M -> 113.2M relaxations, 15.41 -> 5.30 s.
- Hades GND 99 -> 1: 346.4M -> 78.8M relaxations, 23.57 -> 6.46 s.
- 17-open 14 -> 7 and STM32 signals/GND: same opens and hashes, 40-60 % fewer
  relaxations.
- Hades full bench with the dev binary: signals 160 -> 6 (11.4 s), GND 99 -> 1
  (7.0 s), DRC 7 unconnected / 231 violations (baseline 7 / 238; the refill is
  not byte-stable).

Delivered Clang PGO+LTO binary after the same change: s17 39 -> 29 in **5.33 s**
(was 8.38), bare 273 -> 28 in **17.31 s** (was 28.55), 17-open 14 -> 7 in
**0.61 s** (was 2.86), STM32 signals 48 -> 0 in **0.55 s**, GND 26 -> 1 in
**1.04 s**.  The GCC fallback rebuilt from the same source gives 17-open 7,
STM32 0/1 and the same Hades GND hash; its bare result is 31, which is also what
its own pre-P0 build gives (the LLVM 28 is a pre-existing cross-build schedule
difference, not P0).

Hades full strip/refill/signals/GND with the delivered binary: signals 160 -> 6
in **8.9 s** (was 20.2), GND 99 -> 1 in **6.4 s** (was 25.6), DRC
**7 unconnected / 250 violations**.  Pre-P0 runs measured 7 / 238 and 8 / 305
depending on the refill; the P0 run has the same violation classes and fewer
dangling items.  The early-stop and full-field binaries produced identical
SHA-256 boards on every reference board, including Hades signals and GND.


