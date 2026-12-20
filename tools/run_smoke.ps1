# Runs ps2EntryRunner for a bounded time and reports the real exit code.
#
# Why this exists: PowerShell's Start-Process -PassThru leaves ExitCode null for
# a child with redirected streams, so a crashing run looks like a clean exit
# with code 0. This helper drains stdout/stderr on background tasks, waits with
# a timeout, and prints the true exit code - which is how STATUS_STACK_OVERFLOW
# (0xC00000FD) was found.
#
# Usage:
#   .\tools\run_smoke.ps1 -Iso 'C:\path\to\SLPS_258.50' -TimeoutSeconds 60
#   .\tools\run_smoke.ps1 -Seconds 20 -ShowTail
#
# Any PS2X_* environment variables set by the caller are inherited.

param(
    [string]$Exe = "",
    [Parameter(Mandatory = $true)][string]$Iso,
    [int]$Seconds = 20,
    [string]$ErrPath = "",
    [string]$OutPath = "",
    [switch]$ShowTail
)

$ErrorActionPreference = "Stop"

if ([string]::IsNullOrEmpty($Exe)) {
    $scriptDir = Split-Path -Parent $MyInvocation.MyCommand.Path
    $Exe = Join-Path $scriptDir "..\out\build\third_party\PS2Recomp\ps2xRuntime\Debug\ps2EntryRunner.exe"
}

if (-not (Test-Path $Exe)) { throw "Runner not found: $Exe" }
if (-not (Test-Path $Iso)) { throw "Boot ELF not found: $Iso" }

if ([string]::IsNullOrEmpty($ErrPath)) { $ErrPath = Join-Path $env:TEMP "kk_run_err.txt" }
if ([string]::IsNullOrEmpty($OutPath)) { $OutPath = Join-Path $env:TEMP "kk_run_out.txt" }
Remove-Item $ErrPath, $OutPath -ErrorAction SilentlyContinue

$psi = New-Object System.Diagnostics.ProcessStartInfo
$psi.FileName = (Resolve-Path $Exe).Path
$psi.Arguments = '"' + (Resolve-Path $Iso).Path + '"'
$psi.UseShellExecute = $false
$psi.RedirectStandardError = $true
$psi.RedirectStandardOutput = $true

$proc = New-Object System.Diagnostics.Process
$proc.StartInfo = $psi
$null = $proc.Start()

# Drain both pipes concurrently: the guest logs hundreds of KB of DMA/trace
# lines and a full pipe would block the child instead of letting it run.
$errTask = $proc.StandardError.ReadToEndAsync()
$outTask = $proc.StandardOutput.ReadToEndAsync()

$exited = $proc.WaitForExit($Seconds * 1000)
if (-not $exited) {
    Write-Output ("still alive after {0}s (expected for a healthy run)" -f $Seconds)
    $proc.Kill()
    $proc.WaitForExit()
} else {
    $code = $proc.ExitCode -band 0xFFFFFFFF
    $note = switch ($code) {
        0x00000000 { "clean exit" }
        0xC00000FD { "STATUS_STACK_OVERFLOW" }
        0xC0000005 { "ACCESS_VIOLATION" }
        0xC0000409 { "STACK_BUFFER_OVERRUN / fast fail" }
        0x00000003 { "abort() / std::terminate" }
        default { "check the note above" }
    }
    Write-Output ("exited after <={0}s code=0x{1:X8} ({2})" -f $Seconds, $code, $note)
}

[System.IO.File]::WriteAllText($ErrPath, $errTask.Result)
[System.IO.File]::WriteAllText($OutPath, $outTask.Result)
Write-Output ("stderr=" + (Get-Item $ErrPath).Length + " bytes  " + $ErrPath)
Write-Output ("stdout=" + (Get-Item $OutPath).Length + " bytes  " + $OutPath)

if ($ShowTail) {
    Write-Output "--- stderr tail ---"
    Get-Content $ErrPath | Select-Object -Last 15
}
