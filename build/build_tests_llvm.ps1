# Build and run the native tests with the supported Clang/LLVM toolchain.
#
#   pwsh -File build/build_tests_llvm.ps1                 # LTO, all tests
#   pwsh -File build/build_tests_llvm.ps1 -SkipLto        # diagnostic build
#   pwsh -File build/build_tests_llvm.ps1 -Only field_gpu
#   pwsh -File build/build_tests_llvm.ps1 -NoRun
#
#   -Cpu avx2|avx512|baseline|avx|native   and the -ClangRoot / -MsvcRoot /
#   -SdkRoot / -SdkVersion / -BuiltinsLib overrides are the same as in
#   build_llvm.ps1; see build/toolchain.ps1 and README.md.
#
# Clang is the only supported compiler.  There is no GCC/CMake test build any
# more; the retired 2026-11 GCC notes are historical only.
#
# -SkipLto is the diagnostic profile: it is the configuration that exposes the
# GPU window parity issue tracked as PERF_BACKLOG.md E0.  Both profiles must be
# green before --gpu is called supported.
param(
  [string]$OutDir = "build/clang-tests",
  [switch]$SkipLto,
  [string]$Only = "",
  [string]$Board = "",
  [switch]$NoRun,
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
$builtins = @()
if ($tc.Builtins) { $builtins = @($tc.Builtins) }

$objDir = Join-Path $root $OutDir
New-Item -ItemType Directory -Force -Path $objDir | Out-Null
if ($Board) {
  $Board = (Resolve-Path -LiteralPath $Board).Path
} else {
  $n32Board = Join-Path $root "tests/n32/N32-Control-RevF/N32-Control.kicad_pcb"
  if (Test-Path -LiteralPath $n32Board) { $Board = $n32Board }
}
$env:TEMP = (New-Item -ItemType Directory -Force -Path (Join-Path $objDir "temp")).FullName
$env:TMP = $env:TEMP

$flags = @(
  "/std:c++latest", "/O2", "/MT", "/EHsc"
) + @($tc.CpuFlags) + @(
  "/I" + (Join-Path $root "include")
) + @($ExtraCflags)
if (-not $SkipLto) { $flags += "-flto" }

$core = @("geom", "raster", "field_cpu", "field_gpu", "planner", "select",
          "router", "kicad", "zone", "region", "stage5", "repair", "local", "quality")
$tests = @("geom", "kicad", "raster", "field_gpu", "select", "planner",
           "router", "region", "quality")
if ($Only) { $tests = @($Only) }

function Invoke-Clang([string[]]$clangFlags, [string]$out) {
  & $clang @clangFlags /Fo:$out
  if ($LASTEXITCODE -ne 0) { throw "compile failed: $($clangFlags[-1])" }
}

$coreObjs = @()
foreach ($f in $core) {
  $obj = Join-Path $objDir "$f.obj"
  # Always rebuild: a header change (field.hpp, raster.hpp, ...) must not leave
  # a stale object behind.  Ten TUs are cheap compared with a wrong test run.
  Write-Host "cc $f"
  Invoke-Clang ($flags + @("/c", (Join-Path $root "src/$f.cpp"))) $obj
  $coreObjs += $obj
}

$failed = @()
foreach ($t in $tests) {
  $src = Join-Path $root "tests/test_$t.cpp"
  if (-not (Test-Path $src)) { Write-Host "skip $t (no source)"; continue }
  $obj = Join-Path $objDir "test_$t.obj"
  $exe = Join-Path $objDir "test_$t.exe"
  Write-Host "cc $t"
  Invoke-Clang ($flags + @("/c", $src)) $obj
  & $clang @flags @coreObjs $obj @builtins -fuse-ld=lld /Fe:$exe
  if ($LASTEXITCODE -ne 0) { throw "link failed: test_$t" }
  if (-not $NoRun) {
    Write-Host "run test_$t"
    if ($t -eq "kicad" -and $Board) { & $exe $Board } else { & $exe }
    # 2 is the "this machine cannot run it" code (test_field_gpu without a GPU
    # or without NVRTC); it is a skip, not a failure.
    if ($LASTEXITCODE -eq 2) {
      Write-Host "skip test_$t (unavailable)"
    } elseif ($LASTEXITCODE -ne 0) {
      $failed += $t
    }
  }
}

if (-not $NoRun -and $failed.Count -gt 0) {
  Write-Host "FAILED: $($failed -join ', ')"
  exit 1
}
if (-not $NoRun) { Write-Host "all selected tests passed" }
