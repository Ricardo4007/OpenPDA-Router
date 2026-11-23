# Run a command and report its peak working set (Windows has no getrusage).
# Polls the process object because PeakWorkingSet64 is not reliably retained
# after exit for a process started with Start-Process -PassThru.
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [Parameter(ValueFromRemainingArguments = $true)][string[]]$Args
)
$p = Start-Process -FilePath $Exe -ArgumentList $Args -NoNewWindow -PassThru `
    -RedirectStandardOutput "$env:TEMP\peak_out.txt" -RedirectStandardError "$env:TEMP\peak_err.txt"
$peak = 0
while (-not $p.HasExited) {
    try {
        $p.Refresh()
        if ($p.PeakWorkingSet64 -gt $peak) { $peak = $p.PeakWorkingSet64 }
    } catch { }
    Start-Sleep -Milliseconds 100
}
$p.WaitForExit()
"exit=$($p.ExitCode) peakMB=$([math]::Round($peak / 1MB, 1))"
Get-Content "$env:TEMP\peak_err.txt" -Tail 4
