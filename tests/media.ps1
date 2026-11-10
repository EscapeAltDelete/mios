param([Parameter(Mandatory=$true)][string]$Fixture)
$ErrorActionPreference = 'Stop'
$watch = [Diagnostics.Stopwatch]::StartNew()
$process = $null
try {
    $manifest = Get-Content -LiteralPath (Join-Path $Fixture 'manifest.json') -Raw | ConvertFrom-Json
    foreach ($file in $manifest.sha256.PSObject.Properties) {
        if ((Get-FileHash -LiteralPath (Join-Path $Fixture $file.Name) -Algorithm SHA256).Hash.ToLowerInvariant() -ne $file.Value) { throw 'Generated fixture integrity mismatch' }
    }
    $exe = Join-Path $env:USERPROFILE 'Downloads/mios/build/mios-transport-test.exe'
    $output = Join-Path $Fixture 'report.txt'
    $errors = Join-Path $Fixture 'errors.txt'
    $process = Start-Process -FilePath $exe -ArgumentList '--media', $Fixture -WindowStyle Hidden -PassThru -RedirectStandardOutput $output -RedirectStandardError $errors
    if (-not $process.WaitForExit([Math]::Max(1, 16000 - $watch.ElapsedMilliseconds))) { throw 'Generated-media test exceeded its execution budget' }
    Get-Content -LiteralPath $output, $errors
    if ($process.ExitCode -ne 0) { throw 'Generated media transport/decoder regression failed' }
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value "### $($manifest.codec): generated software media"
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value 'Shared SRTP packetization/reassembly and bundled software decoder. Timings are hosted CPU processing, not device/network/GPU/display latency.'
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value '```text'
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value ((Get-Content -LiteralPath $output) -join "`n")
    Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value '```'
} finally {
    if ($process -and -not $process.HasExited) { $process.Kill($true); $process.WaitForExit(1000) | Out-Null }
}
