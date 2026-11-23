# Shared toolchain discovery for the Clang/LLVM build and test scripts.
#
# Dot-source this file, then call Get-OpenPdaToolchain.  Every setting has a
# default that matches the reference machine and can be overridden by a
# parameter on the calling script (highest priority) or by an environment
# variable (handy for CI and for other machines):
#
#   OPENPDA_LLVM_ROOT    LLVM install: bin\clang-cl.exe, bin\llvm-profdata.exe
#                        and lib\clang\<ver>\lib\windows\clang_rt.builtins-x86_64.lib
#   OPENPDA_BUILTINS_LIB explicit clang_rt.builtins-x86_64.lib path
#   OPENPDA_MSVC_ROOT    MSVC tools directory, ...\VC\Tools\MSVC\<version>
#   OPENPDA_WINSDK_ROOT  Windows SDK root, ...\Windows Kits\10
#   OPENPDA_WINSDK_VER   SDK version directory under Include\ and Lib\
#   OPENPDA_CUDA_ROOT    CUDA toolkit root (bin\nvcc.exe)
#   OPENPDA_CUDA_ARCH    nvcc cubin target, default sm_89
#   OPENPDA_CPU          code-generation baseline, see Get-CpuFlags
#
# Detection order per setting: parameter, environment variable, PATH, the
# reference install location, then a clear error.  The pinned SHA-256 values in
# ARTIFACTS.md are only guaranteed for the reference toolchain (Clang 23.1.5,
# MSVC 14.51, SDK 10.0.26100.0, AVX2, frozen profile) -- see README.md.

function Get-CpuFlags {
  param([string]$Cpu)

  $key = $Cpu.Trim().ToLowerInvariant()
  switch ($key) {
    "avx2"     { return @("/arch:AVX2") }
    "avx512"   { return @("/arch:AVX512") }
    "avx512f"  { return @("/arch:AVX512F") }
    "avx"      { return @("/arch:AVX") }
    "baseline" { return @() }
    "sse2"     { return @() }
    "native"   { return @("-march=native") }
  }
  # Escape hatch for a flag this script does not know yet (AVX10.x, ...).
  if ($key.StartsWith("/arch:") -or $key.StartsWith("-march=")) {
    return @($Cpu)
  }
  throw ("Unknown -Cpu '{0}'. Use avx2 (default), avx512, avx512f, avx, " +
         "baseline, native, or an explicit /arch:... / -march=... flag." -f $Cpu)
}

function Get-ExistingMsvcRoots {
  $roots = @()
  $vswhere = Join-Path ${env:ProgramFiles(x86)} "Microsoft Visual Studio\Installer\vswhere.exe"
  if (Test-Path -LiteralPath $vswhere) {
    $installs = & $vswhere -latest -products * `
      -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 `
      -property installationPath 2>$null
    foreach ($i in @($installs)) {
      if ($i) { $roots += (Join-Path $i "VC\Tools\MSVC") }
    }
  }
  foreach ($pat in @("${env:ProgramFiles}\Microsoft Visual Studio\*\*\VC\Tools\MSVC",
                     "${env:ProgramFiles(x86)}\Microsoft Visual Studio\*\*\VC\Tools\MSVC")) {
    $roots += @(Get-ChildItem -Path $pat -Directory -ErrorAction SilentlyContinue |
      ForEach-Object { $_.FullName })
  }
  return @($roots | Where-Object { $_ -and (Test-Path -LiteralPath $_) } | Select-Object -Unique)
}

# Tolerant version parse: "14.51.36231", "10.0.26100.0" and CUDA's "v13.4"
# all have to compare.  Missing components are filled with zero.
function ConvertTo-SortableVersion {
  param([string]$Name)

  $text = $Name.TrimStart("v", "V")
  $parts = @($text -split "\.")
  if ($parts.Count -lt 1 -or $parts.Count -gt 4) { return $null }
  $numbers = @()
  foreach ($p in $parts) {
    $n = 0
    if (-not [int]::TryParse($p, [ref]$n)) { return $null }
    $numbers += $n
  }
  while ($numbers.Count -lt 3) { $numbers += 0 }
  return (New-Object version ($numbers -join "."))
}

function Get-NewestVersionDirectory {
  param([object[]]$Directories)

  $best = $null
  $bestVersion = $null
  foreach ($d in @($Directories)) {
    $v = ConvertTo-SortableVersion $d.Name
    if ($v -ne $null -and ($bestVersion -eq $null -or $v -gt $bestVersion)) {
      $best = $d.FullName
      $bestVersion = $v
    }
  }
  return $best
}

function Resolve-LlvmRoot {
  param([string]$Root)

  if (-not $Root) { $Root = $env:OPENPDA_LLVM_ROOT }
  if (-not $Root) {
    $cmd = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
    if ($cmd) { $Root = Split-Path -Parent (Split-Path -Parent $cmd.Source) }
  }
  if (-not $Root) {
    foreach ($c in @("D:\ProgramFiles\LLVM", (Join-Path $env:ProgramFiles "LLVM"), "C:\LLVM")) {
      if (Test-Path -LiteralPath (Join-Path $c "bin\clang-cl.exe")) { $Root = $c; break }
    }
  }
  if (-not $Root -or -not (Test-Path -LiteralPath (Join-Path $Root "bin\clang-cl.exe"))) {
    throw "clang-cl.exe not found. Pass -ClangRoot or set OPENPDA_LLVM_ROOT to the LLVM install directory."
  }
  return (Resolve-Path -LiteralPath $Root).Path
}

function Resolve-MsvcRoot {
  param([string]$Root)

  if (-not $Root) { $Root = $env:OPENPDA_MSVC_ROOT }
  if ($Root) {
    if (-not (Test-Path -LiteralPath (Join-Path $Root "include"))) {
      throw "MSVC root '$Root' has no include directory (expected ...\VC\Tools\MSVC\<version>)."
    }
    return (Resolve-Path -LiteralPath $Root).Path
  }
  $versions = @()
  foreach ($r in (Get-ExistingMsvcRoots)) {
    $versions += @(Get-ChildItem -LiteralPath $r -Directory -ErrorAction SilentlyContinue)
  }
  $pick = Get-NewestVersionDirectory $versions
  if (-not $pick) {
    throw "No MSVC C++ tools found. Pass -MsvcRoot or set OPENPDA_MSVC_ROOT to ...\VC\Tools\MSVC\<version>."
  }
  return $pick
}

function Resolve-WinSdk {
  param([string]$Root, [string]$Version)

  if (-not $Root) { $Root = $env:OPENPDA_WINSDK_ROOT }
  if (-not $Root) { $Root = Join-Path ${env:ProgramFiles(x86)} "Windows Kits\10" }
  if (-not (Test-Path -LiteralPath $Root)) {
    throw "Windows SDK root '$Root' not found. Pass -SdkRoot or set OPENPDA_WINSDK_ROOT."
  }
  $Root = (Resolve-Path -LiteralPath $Root).Path
  if (-not $Version) { $Version = $env:OPENPDA_WINSDK_VER }
  if (-not $Version) {
    $dirs = @(Get-ChildItem -LiteralPath (Join-Path $Root "Include") -Directory -ErrorAction SilentlyContinue)
    $usable = @()
    foreach ($d in $dirs) {
      $um = Join-Path $d.FullName "um\Windows.h"
      $lib = Join-Path $Root ("Lib\{0}\um\x64" -f $d.Name)
      if ((Test-Path -LiteralPath $um) -and (Test-Path -LiteralPath $lib)) { $usable += $d }
    }
    $pick = Get-NewestVersionDirectory $usable
    if ($pick) { $Version = Split-Path -Leaf $pick }
  }
  if (-not $Version) {
    throw "No usable Windows SDK version under '$Root\Include'. Pass -SdkVersion or set OPENPDA_WINSDK_VER."
  }
  if (-not (Test-Path -LiteralPath (Join-Path $Root "Include\$Version\um\Windows.h"))) {
    throw "SDK $Version under '$Root' has no Include\$Version\um\Windows.h."
  }
  return @{ Root = $Root; Version = $Version }
}

function Resolve-CudaRoot {
  param([string]$Root)

  if (-not $Root) { $Root = $env:OPENPDA_CUDA_ROOT }
  if (-not $Root) { $Root = $env:CUDA_PATH }
  if (-not $Root) {
    $cmd = Get-Command nvcc.exe -ErrorAction SilentlyContinue
    if ($cmd) { $Root = Split-Path -Parent (Split-Path -Parent $cmd.Source) }
  }
  if (-not $Root) {
    $dirs = @(Get-ChildItem -Path "${env:ProgramFiles}\NVIDIA GPU Computing Toolkit\CUDA\*" `
      -Directory -ErrorAction SilentlyContinue)
    $pick = Get-NewestVersionDirectory $dirs
    if ($pick) { $Root = $pick }
  }
  if (-not $Root -or -not (Test-Path -LiteralPath (Join-Path $Root "bin\nvcc.exe"))) {
    throw "nvcc.exe not found. Pass -CudaRoot or set OPENPDA_CUDA_ROOT/CUDA_PATH to the CUDA toolkit root."
  }
  return (Resolve-Path -LiteralPath $Root).Path
}

function Get-OpenPdaToolchain {
  param(
    [string]$ClangRoot = "",
    [string]$MsvcRoot = "",
    [string]$SdkRoot = "",
    [string]$SdkVersion = "",
    [string]$BuiltinsLib = "",
    [string]$Cpu = ""
  )

  if (-not $Cpu) { $Cpu = $env:OPENPDA_CPU }
  if (-not $Cpu) { $Cpu = "avx2" }

  $llvm = Resolve-LlvmRoot $ClangRoot
  $clang = Join-Path $llvm "bin\clang-cl.exe"
  $profdata = Join-Path $llvm "bin\llvm-profdata.exe"

  if (-not $BuiltinsLib) {
    if ($env:OPENPDA_BUILTINS_LIB) {
      $BuiltinsLib = $env:OPENPDA_BUILTINS_LIB
    } else {
      $dirs = @(Get-ChildItem -Path (Join-Path $llvm "lib\clang\*\lib\windows") -Directory -ErrorAction SilentlyContinue |
        ForEach-Object { $_.FullName })
      $best = $null
      $bestVersion = $null
      foreach ($d in $dirs) {
        $leaf = Split-Path -Leaf (Split-Path -Parent (Split-Path -Parent $d))
        $lib = Join-Path $d "clang_rt.builtins-x86_64.lib"
        $v = 0
        if ([int]::TryParse($leaf, [ref]$v) -and (Test-Path -LiteralPath $lib) -and
            ($bestVersion -eq $null -or $v -gt $bestVersion)) {
          $best = $lib
          $bestVersion = $v
        }
      }
      if ($best) { $BuiltinsLib = $best }
    }
  }
  if ($BuiltinsLib -and -not (Test-Path -LiteralPath $BuiltinsLib)) {
    throw "builtins library '$BuiltinsLib' not found."
  }

  $msvc = Resolve-MsvcRoot $MsvcRoot
  $sdk = Resolve-WinSdk $SdkRoot $SdkVersion

  return [pscustomobject]@{
    Clang     = $clang
    Profdata  = $profdata
    Builtins  = $BuiltinsLib
    LlvmRoot  = $llvm
    Msvc      = $msvc
    Sdk       = $sdk.Root
    SdkVer    = $sdk.Version
    Cpu       = $Cpu
    CpuFlags  = @(Get-CpuFlags $Cpu)
  }
}

# The INCLUDE/LIB layout the compiler and nvcc both expect.  The reference
# machine cannot use vcvars64.bat (it fails on the "(x86)" path), so the two
# variables are set by hand; nvcc additionally needs MSVC's cl.exe on PATH.
function Set-MsvcEnvironment {
  param($Toolchain)

  $msvc = $Toolchain.Msvc
  $sdk = $Toolchain.Sdk
  $ver = $Toolchain.SdkVer
  $env:INCLUDE = "$msvc\include;$sdk\Include\$ver\ucrt;$sdk\Include\$ver\um;$sdk\Include\$ver\shared"
  $env:LIB = "$msvc\lib\x64;$sdk\Lib\$ver\ucrt\x64;$sdk\Lib\$ver\um\x64"
}
