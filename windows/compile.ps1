$ErrorActionPreference = 'Stop'
$sources = @('windows/mios.cpp', 'windows/transport.cpp', 'windows/usb.cpp', 'windows/audio.cpp', 'windows/control.cpp',
    'tests/decoder.cpp', 'tests/rtp.cpp', 'tests/audio_acceptance.cpp', 'tests/trace.cpp')
$inputs = @('windows/compile.ps1', 'windows/ffmpeg.ps1', 'windows/ffmpeg.sh') + @(
    Get-ChildItem windows, common, tests -File -Recurse -Filter '*.h' | ForEach-Object { [IO.Path]::GetRelativePath($PWD.Path, $_.FullName) }
)
$compiler = (Get-Item (Get-Command cl.exe).Source).VersionInfo.FileVersion + (Get-FileHash "$env:MIOS_EMBER/include/emberwave.h").Hash
$shared = (@($compiler) + @($inputs | Sort-Object | ForEach-Object { $_ + ':' + (Get-FileHash -LiteralPath $_ -Algorithm SHA256).Hash })) -join "`n"
$manifest = Join-Path $env:MIOS_BUILD 'objects.json'
$previous = if (Test-Path -LiteralPath $manifest) { Get-Content -LiteralPath $manifest -Raw | ConvertFrom-Json -AsHashtable } else { @{} }
$current = @{}
$missing = @()
foreach ($source in $sources) {
    $name = [IO.Path]::GetFileNameWithoutExtension($source)
    $object = Join-Path $env:MIOS_BUILD "$name.obj"
    $data = [Text.Encoding]::UTF8.GetBytes($shared + "`n" + (Get-FileHash -LiteralPath $source -Algorithm SHA256).Hash)
    $signature = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($data))
    $cached = $previous[$name]
    if ($cached -and $cached.input -eq $signature -and (Test-Path -LiteralPath $object)) {
        if ((Get-FileHash -LiteralPath $object -Algorithm SHA256).Hash -ne $cached.output) { throw "Cached object integrity mismatch: $name" }
        $current[$name] = $cached
    } else {
        $missing += $source
        $current[$name] = @{ input = $signature }
    }
}
Write-Host "Windows objects: $($sources.Count - $missing.Count) verified, $($missing.Count) to compile"
if ($missing.Count) {
    & cl.exe /nologo /c /MP /std:c++20 /EHsc /utf-8 /W4 /WX /O2 /MT /DUNICODE /D_UNICODE /DNOMINMAX "/external:I$env:MIOS_FFMPEG/include" "/external:I$env:MIOS_SECURITY/include" "/external:I$env:MIOS_EMBER/include" /external:W0 $missing "/Fo$env:MIOS_BUILD\"
    if ($LASTEXITCODE) { throw 'Windows source compilation failed' }
    foreach ($source in $missing) {
        $name = [IO.Path]::GetFileNameWithoutExtension($source)
        $current[$name].output = (Get-FileHash -LiteralPath (Join-Path $env:MIOS_BUILD "$name.obj") -Algorithm SHA256).Hash
    }
}
$current | ConvertTo-Json | Set-Content -Encoding ascii -LiteralPath $manifest
