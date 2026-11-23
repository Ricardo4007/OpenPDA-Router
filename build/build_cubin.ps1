# Build cuda_probe/field_kernels.cubin (the SASS blob embedded in the router).
#
#   pwsh -File build/build_cubin.ps1                    # sm_89, reference machine
#   pwsh -File build/build_cubin.ps1 -CudaArch sm_86    # another GPU family
#   pwsh -File build/build_cubin.ps1 -Ptx               # PTX instead of SASS
#
# nvcc needs cl.exe and the MSVC/SDK headers even for a device-only build, and
# vcvars64.bat cannot be used on the reference machine (it fails on the "(x86)"
# path), so PATH/INCLUDE/LIB are assembled here exactly like the C++ build does.
#
# The blob is only used at runtime when its compute capability matches
# kCubinCcMajor/kCubinCcMinor in src/field_gpu.cpp; every other GPU falls back
# to NVRTC (which needs the CUDA runtime DLLs on the target machine).  After
# changing -CudaArch run the same arch through
#
#   python build/sync_cubin.py --arch <same arch>
#
# so the constants, the kernel text and src/field_cubin.inc stay in sync.
param(
  [string]$CudaRoot = "",
  [string]$CudaArch = "",
  [string]$MsvcRoot = "",
  [string]$SdkRoot = "",
  [string]$SdkVersion = "",
  [string]$Out = "",
  [switch]$Ptx
)

$ErrorActionPreference = "Stop"
. (Join-Path $PSScriptRoot "toolchain.ps1")

$root = Split-Path -Parent $PSScriptRoot
# Only MSVC/SDK are needed here: the cubin build must not require LLVM, and the
# C++ build must not require CUDA.
$sdk = Resolve-WinSdk $SdkRoot $SdkVersion
$tc = @{
  Msvc   = Resolve-MsvcRoot $MsvcRoot
  Sdk    = $sdk.Root
  SdkVer = $sdk.Version
}
$cuda = Resolve-CudaRoot $CudaRoot
$nvcc = Join-Path $cuda "bin\nvcc.exe"
$cl = Join-Path $tc.Msvc "bin\Hostx64\x64\cl.exe"

$arch = $CudaArch
if (-not $arch) { $arch = $env:OPENPDA_CUDA_ARCH }
if (-not $arch) { $arch = "sm_89" }
if ($arch -notmatch '^sm_[0-9]+$') {
  throw "Unknown -CudaArch '$arch': expected an nvcc architecture such as sm_89, sm_86 or sm_120."
}

$source = Join-Path $root "cuda_probe\field_kernels.cu"
if (-not $Out) {
  if ($Ptx) { $Out = "cuda_probe/field_kernels.ptx" } else { $Out = "cuda_probe/field_kernels.cubin" }
}
$outFile = if ([System.IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $root $Out }

Set-MsvcEnvironment $tc
$env:PATH = "$($tc.Msvc)\bin\Hostx64\x64;$env:PATH"

Write-Host ("toolchain: nvcc {0} | msvc {1} | sdk {2} | arch {3}" -f $nvcc, $tc.Msvc, $tc.SdkVer, $arch)
$mode = if ($Ptx) { "-ptx" } else { "-cubin" }
& $nvcc $mode "--use-local-env" "-arch=$arch" "-O3" "-ccbin" $cl $source "-o" $outFile
if ($LASTEXITCODE -ne 0) { throw "nvcc failed: $LASTEXITCODE" }

$size = (Get-Item -LiteralPath $outFile).Length
Write-Host ("{0} {1} bytes -> {2}" -f $(if ($Ptx) { "PTX" } else { "CUBIN" }), $size, $Out)

# PTX is forward-compatible (the driver JITs it), SASS is not: a mismatched
# cubin is silently ignored by the router and costs it the NVRTC fallback.
if (-not $Ptx) {
  $gpuSrc = Join-Path $root "src\field_gpu.cpp"
  $text = Get-Content -LiteralPath $gpuSrc -Raw
  $majMatch = [regex]::Match($text, 'kCubinCcMajor = (\d+);')
  $minMatch = [regex]::Match($text, 'kCubinCcMinor = (\d+);')
  if (-not $majMatch.Success -or -not $minMatch.Success) {
    Write-Warning "could not read kCubinCcMajor/kCubinCcMinor from src/field_gpu.cpp"
  } else {
    $number = [int]($arch -replace '^sm_', '')
    $maj = [int][math]::Floor($number / 10)
    $min = $number % 10
    $expected = "{0}.{1}" -f $majMatch.Groups[1].Value, $minMatch.Groups[1].Value
    if ($maj -ne [int]$majMatch.Groups[1].Value -or $min -ne [int]$minMatch.Groups[1].Value) {
      Write-Warning (("this cubin is sm_{0} but src/field_gpu.cpp embeds for compute {1}; " +
        "run 'python build/sync_cubin.py --arch {2}' or the router will ignore the blob") -f $number, $expected, $arch)
    } else {
      Write-Host ("blob architecture matches src/field_gpu.cpp (compute {0})" -f $expected)
    }
  }
}
