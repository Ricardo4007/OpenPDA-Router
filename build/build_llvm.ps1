# Build openpda-route with Clang/LLVM for the MSVC target.
#
#   pwsh -File build/build_llvm.ps1 [-Out build/openpda-route-llvm.exe] [-SkipPgo]
#                                   [-Cpu avx2|avx512|baseline|avx|native]
#                                   [-ClangRoot <llvm>] [-MsvcRoot <msvc>]
#                                   [-SdkRoot <sdk>] [-SdkVersion <ver>]
#                                   [-ExtraCflags <flag>,...]
#
# PGO training uses STM32 and Hades by default. -TrainN32 selects the N32
# functional workload. -TrainMixed includes both workloads in one profile.
# -TrainFocused includes the benchmark phases in both normal and focused mode.
#
# Uses the Visual Studio BuildTools C++ headers/libs and the Windows SDK, then
# clang-cl + lld-link.  Stage 1 is instrumented, stage 2 is profile-use with LTO.
#
# Toolchain discovery and every override live in build/toolchain.ps1; the
# reference defaults (Clang 23.1.5, MSVC 14.51, SDK 10.0.26100.0, /arch:AVX2)
# reproduce the pinned delivery, other machines can be targeted with the
# parameters above or the OPENPDA_* environment variables.  See README.md.
param(
  [string]$Out = "build/openpda-route-llvm.exe",
  [string]$ObjDir = "build_llvm",
  [string]$Profile = "",
  [switch]$TrainN32,
  [switch]$TrainFocused,
  [switch]$TrainMixed,
  [switch]$SkipPgo,
  [string]$Cpu = "",
  [string]$ClangRoot = "",
  [string]$MsvcRoot = "",
  [string]$SdkRoot = "",
  [string]$SdkVersion = "",
  [string]$BuiltinsLib = "",
  [string[]]$ExtraCflags = @()
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

$root = Split-Path -Parent $PSScriptRoot
$tc = Get-OpenPdaToolchain -ClangRoot $ClangRoot -MsvcRoot $MsvcRoot -SdkRoot $SdkRoot `
  -SdkVersion $SdkVersion -BuiltinsLib $BuiltinsLib -Cpu $Cpu
Set-MsvcEnvironment $tc
Write-Host ("toolchain: {0} | msvc {1} | sdk {2} | cpu {3}" -f $tc.Clang, $tc.Msvc, $tc.SdkVer, $tc.Cpu)

$clang = $tc.Clang
$profdata = $tc.Profdata
$obj = Join-Path $root $ObjDir
$prof = Join-Path $obj "prof"
$tmp = Join-Path $env:TEMP ("llvm-train-" + (Split-Path -Leaf $obj))
New-Item -ItemType Directory -Force -Path $obj, $prof, $tmp | Out-Null
# A previous instrumented run may still be alive and hold the output exe open.
Get-Process openpda-route-gen -ErrorAction SilentlyContinue | Stop-Process -Force
Get-ChildItem $prof -Filter *.profraw -ErrorAction SilentlyContinue | Remove-Item -Force

$defs = @(
  "geom", "raster", "field_cpu", "field_gpu", "planner", "select",
  "router", "kicad", "zone", "region", "stage5", "repair", "local", "quality", "main"
)
$flags = @(
  "/std:c++latest", "/O2", "/MT", "/EHsc"
) + @($tc.CpuFlags) + @(
  "-flto",
  "/I" + (Join-Path $root "include")
) + @($ExtraCflags)
# `-flto` is the clang driver option; `/GL` is accepted by clang-cl but ignored
# (measured: "argument unused"), so it would silently produce a non-LTO link.
$genFlags = @("-fprofile-generate")
$useFlags = @("-fprofile-use=" + (Join-Path $obj "openpda.profdata"))

function Compile-All($extra, $outFile) {
  foreach ($f in $defs) {
    & $clang @flags @extra /c (Join-Path $root "src/$f.cpp") /Fo:(Join-Path $obj "$f.obj")
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $f" }
  }
  $objs = $defs | ForEach-Object { Join-Path $obj "$_.obj" }
  # The explicit builtins archive is the reference setup; if it was not found,
  # let clang-cl resolve its own runtime instead of passing an empty argument.
  $runtime = @()
  if ($tc.Builtins) { $runtime = @($tc.Builtins) }
  & $clang @flags @extra @objs @runtime -fuse-ld=lld /Brepro /Fe:$outFile
  if ($LASTEXITCODE -ne 0) { throw "link failed" }
}

# Delivery builds can freeze the profile after a training run and rebuild from
# it.  The profile is the only non-reproducible input: with a fixed profile the
# compile+link is deterministic (`/Brepro`), so the delivery SHA can be
# reproduced and recorded.  Training still has to be run once to produce it.
if ($Profile) {
  $resolved = (Resolve-Path $Profile).Path
  Write-Host "== frozen profile: $resolved =="
  Compile-All @("-fprofile-use=" + $resolved) (Join-Path $root $Out)
  Write-Host "LLVM PGO+LTO binary: $Out"
  exit 0
}

if ($SkipPgo) {
  Write-Host "== single-stage build =="
  Compile-All @() (Join-Path $root $Out)
  Write-Host "LLVM binary: $Out"
  exit 0
}

if (-not (Test-Path -LiteralPath $profdata)) {
  throw "llvm-profdata.exe not found at '$profdata'; a PGO training build needs it (use -SkipPgo or fix -ClangRoot)."
}

Write-Host "== stage 1: instrumented build =="
Compile-All $genFlags (Join-Path $obj "openpda-route-gen.exe")

Write-Host "== stage 2: training =="
$env:LLVM_PROFILE_FILE = Join-Path $prof "%p.profraw"
$gen = Join-Path $obj "openpda-route-gen.exe"
if ($TrainN32 -or $TrainMixed) {
  $n32Python = Join-Path $root ".venv/Scripts/python.exe"
  if (-not (Test-Path -LiteralPath $n32Python)) { $n32Python = "python" }
  & $n32Python (Join-Path $root "bench/train_n32_pgo.py") $gen (Join-Path $obj "n32_training")
  if ($LASTEXITCODE -ne 0) { throw "N32 PGO workload failed: $LASTEXITCODE" }
}
if (-not $TrainN32 -or $TrainMixed -or $TrainFocused) {
# Train on the two pinned benchmark boards, not %TEMP% copies.  The budgets are
# deliberately generous: an instrumented run is ~7x slower, and a budget that
# cuts a training run short makes the profile (and the PGO code layout) depend
# on machine load.  A1 measured three builds of one source with different
# layouts, so this script must give the profile a deterministic, representative
# workload.
$stm_board = Join-Path $root "tests/stm32/cmiv-stm32f103c8-bare.kicad_pcb"
$hades_board = Join-Path $root "tests/hades/HadesMicro/HadesMicro.kicad_pcb"
$py = Join-Path $root ".venv/Scripts/python.exe"
if (-not (Test-Path $py)) { $py = "python" }
$rulesH = @("--clearance", "0.15", "--track-width", "0.25", "--via-diameter", "0.8",
            "--via-drill", "0.4", "--hole-to-hole", "0.25", "--edge-clearance", "0.5")
$hades_bare = Join-Path $tmp "hades_bare.kicad_pcb"
& $py (Join-Path $root "bench/strip_tracks.py") --board $hades_board `
    --output $hades_bare --origin auto | Out-Null
if ($LASTEXITCODE -ne 0) { throw "strip_tracks failed: $LASTEXITCODE" }

$train = @()
$train += ,(@("--board", $stm_board, "--output", "$tmp/stm_s.kicad_pcb", "--phase", "signals",
    "--report", "$tmp/stm_s.json", "--time-budget", "180", "--threads", "1"))
$train += ,(@("--board", "$tmp/stm_s.kicad_pcb", "--output", "$tmp/stm_g.kicad_pcb", "--phase", "gnd",
    "--report", "$tmp/stm_g.json", "--time-budget", "180", "--threads", "1"))
$train += ,(@("--board", $hades_bare, "--output", "$tmp/hades_s.kicad_pcb", "--phase", "signals",
    "--report", "$tmp/hades_s.json", "--time-budget", "300", "--threads", "1", "--no-rip",
    "--batch", "7", "--pair-order", "nearest", "--cycles", "2") + $rulesH)
$train += ,(@("--board", "$tmp/hades_s.kicad_pcb", "--output", "$tmp/hades_g.kicad_pcb", "--phase", "gnd",
    "--report", "$tmp/hades_g.json", "--time-budget", "300", "--threads", "1",
    "--batch", "7", "--pair-order", "nearest", "--cycles", "2") + $rulesH)
$train += ,(@("--board", $stm_board, "--output", "$tmp/r.kicad_pcb", "--phase", "signals",
    "--nets", "+3.3V", "--region", "RECT:0,0,40,30", "--direction", "0,90,180,270",
    "--report", "$tmp/r.json", "--time-budget", "60", "--threads", "1", "--no-rip"))
# Exercise both the normal and focused CPU paths on the same four phases.
if ($TrainFocused) {
  $focused = foreach ($run in $train[0..3]) { ,($run + @("--focused-field")) }
  for ($i = 0; $i -lt $focused.Count; ++$i) { $train[$i] += "--no-focused-field" }
  $train += $focused
  # Include unequal planar prices in the profile for the weighted CPU paths.
  foreach ($run in $focused) { $train += ,($run + @("--layer-cost", "B.Cu=3")) }
}
foreach ($run in $train) {
  & $gen @run | Out-Null
  if ($LASTEXITCODE -ne 0 -and $LASTEXITCODE -ne 3) { throw "training run failed: $LASTEXITCODE" }
}
}

$raw = @(Get-ChildItem $prof -Filter *.profraw -ErrorAction SilentlyContinue)
Write-Host "profile files: $($raw.Count)"
if ($raw.Count -eq 0) { throw "no .profraw written; training did not run" }
& $profdata merge -o (Join-Path $obj "openpda.profdata") @($raw | ForEach-Object { $_.FullName })
if ($LASTEXITCODE -ne 0) { throw "llvm-profdata merge failed" }

Write-Host "== stage 3: profile-use + LTO build =="
Compile-All $useFlags (Join-Path $root $Out)
Write-Host "LLVM PGO+LTO binary: $Out"
