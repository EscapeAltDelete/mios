param([string]$File, [string[]]$Arguments, [string]$Name, [int]$Timeout)
$ErrorActionPreference = 'Stop'
$output = Join-Path $env:MIOS_BUILD "$Name.txt"
$errors = Join-Path $env:MIOS_BUILD "$Name-errors.txt"
$process = Start-Process -FilePath $File -ArgumentList $Arguments -WindowStyle Hidden -PassThru -RedirectStandardOutput $output -RedirectStandardError $errors
if (-not $process.WaitForExit($Timeout)) {
    $process.Kill($true)
    $process.WaitForExit(1000) | Out-Null
    throw "$Name exceeded its execution deadline"
}
Get-Content $output, $errors
if ($process.ExitCode -ne 0) { throw "$Name failed: $($process.ExitCode)" }
