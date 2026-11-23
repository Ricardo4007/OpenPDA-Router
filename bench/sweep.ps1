# Sweep router options on one board and print the internal open count for each.
# Usage: powershell -File bench/sweep.ps1 -Board <pcb> -OutDir <dir>
param(
    [Parameter(Mandatory = $true)][string]$Board,
    [Parameter(Mandatory = $true)][string]$OutDir
)
$ErrorActionPreference = "Continue"
$bin = "build\openpda-route.exe"
$rules = @("--via-diameter", "0.7", "--via-drill", "0.3", "--hole-to-hole", "0.305",
           "--edge-clearance", "0.254", "--clearance", "0.1524")
New-Item -ItemType Directory -Force $OutDir | Out-Null

$configs = @(
    @{ tag = "base";       args = @() },
    @{ tag = "rip300";     args = @("--rip-pen", "300") },
    @{ tag = "rip1200";    args = @("--rip-pen", "1200") },
    @{ tag = "perm";       args = @("--permissive-via") },
    @{ tag = "depth3";     args = @("--repair-depth", "3") },
    @{ tag = "stagnant6";  args = @("--stagnant", "6", "--passes", "8") },
    @{ tag = "netlocal";   args = @("--net-local-commit") }
)

foreach ($c in $configs) {
    $report = Join-Path $OutDir ("r_" + $c.tag + ".json")
    $out = Join-Path $OutDir ("b_" + $c.tag + ".kicad_pcb")
    $argv = @("--board", $Board, "--output", $out, "--phase", "signals",
              "--report", $report, "--time-budget", "90") + $rules + $c.args
    & $bin @argv 2>&1 | Out-Null
    if (Test-Path $report) {
        $j = Get-Content $report -Raw | ConvertFrom-Json
        "{0,-12} open {1,3} -> {2,3}  routes {3,3}  {4,6:N1}s" -f $c.tag,
            $j.open_before_total, $j.open_after_total, $j.routes, $j.seconds
    }
    else { "{0,-12} NO REPORT" -f $c.tag }
}
