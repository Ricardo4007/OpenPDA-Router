# Build and run the native tests with the supported Clang/LLVM toolchain.
#
#   pwsh -File build/build_tests_llvm.ps1                 # LTO, all tests
#   pwsh -File build/build_tests_llvm.ps1 -SkipLto        # diagnostic build
#   pwsh -File build/build_tests_llvm.ps1 -Only field_gpu
#   pwsh -File build/build_tests_llvm.ps1 -NoRun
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
  [switch]$NoRun
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$clang = "D:\ProgramFiles\LLVM\bin\clang-cl.exe"
$msvc = "C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\VC\Tools\MSVC\14.51.36231"
$sdk = "C:\Program Files (x86)\Windows Kits\10"
$sdkVer = "10.0.26100.0"
$env:INCLUDE = "$msvc\include;$sdk\Include\$sdkVer\ucrt;$sdk\Include\$sdkVer\um;$sdk\Include\$sdkVer\shared"
$env:LIB = "$msvc\lib\x64;$sdk\Lib\$sdkVer\ucrt\x64;$sdk\Lib\$sdkVer\um\x64"
$builtins = "D:\ProgramFiles\LLVM\lib\clang\23\lib\windows\clang_rt.builtins-x86_64.lib"

$objDir = Join-Path $root $OutDir
New-Item -ItemType Directory -Force -Path $objDir | Out-Null

$flags = @(
  "/std:c++latest", "/O2", "/MT", "/EHsc", "/arch:AVX2",
  "/I" + (Join-Path $root "include")
)
if (-not $SkipLto) { $flags += "-flto" }

$core = @("geom", "raster", "field_cpu", "field_gpu", "planner", "select",
          "router", "kicad", "zone", "region")
$tests = @("geom", "kicad", "raster", "field_gpu", "select", "planner",
           "router", "region")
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
  & $clang @flags @coreObjs $obj $builtins -fuse-ld=lld /Fe:$exe
  if ($LASTEXITCODE -ne 0) { throw "link failed: test_$t" }
  if (-not $NoRun) {
    Write-Host "run test_$t"
    & $exe
    if ($LASTEXITCODE -ne 0) { $failed += $t }
  }
}

if (-not $NoRun -and $failed.Count -gt 0) {
  Write-Host "FAILED: $($failed -join ', ')"
  exit 1
}
if (-not $NoRun) { Write-Host "all selected tests passed" }
