param([Parameter(Mandatory=$true)][ValidateSet('startup','reuse','repair','replacement','concurrency','links','permissions')][string]$Case)
$ErrorActionPreference = 'Stop'
$watch = [Diagnostics.Stopwatch]::StartNew()
$build = Join-Path $env:USERPROFILE 'Downloads/mios/build'
$root = Join-Path $env:USERPROFILE 'Downloads/mios/application'
$stage = Join-Path $build "portable $Case"
New-Item -ItemType Directory -Force $stage | Out-Null
$exe = Join-Path $stage 'mios.exe'
Copy-Item (Join-Path $build 'mios.exe') $exe
$script:sequence = 0
$script:owned = [Collections.Generic.List[Diagnostics.Process]]::new()
function Start-Mios([string]$Arguments, [string]$Location = $stage) {
    $script:sequence++
    $process = Start-Process -FilePath $exe -ArgumentList $Arguments -WorkingDirectory $Location -WindowStyle Hidden -PassThru -RedirectStandardOutput (Join-Path $stage "$script:sequence-out.txt") -RedirectStandardError (Join-Path $stage "$script:sequence-error.txt")
    $script:owned.Add($process)
    return $process
}
function Finish-Mios([Diagnostics.Process]$Process, [bool]$Success = $true) {
    $remaining = [Math]::Min(3000, 14000 - $watch.ElapsedMilliseconds)
    if ($remaining -le 0 -or -not $Process.WaitForExit($remaining)) { $Process.Kill($true); throw 'Portable runtime test exceeded its deadline' }
    if (($Process.ExitCode -eq 0) -ne $Success) {
        foreach ($log in Get-ChildItem $stage -Filter '*-error.txt' | Sort-Object Name) {
            Write-Output "Portable subprocess stderr: $($log.Name)"
            Get-Content -LiteralPath $log.FullName
        }
        if ($Process.ExitCode -eq -1073741819) {
            Get-WinEvent -FilterHashtable @{ LogName = 'Application'; Id = 1000; StartTime = $Process.StartTime } -MaxEvents 3 -ErrorAction SilentlyContinue |
                ForEach-Object { Write-Output $_.ToXml() }
        }
        throw "Unexpected portable runtime exit: $($Process.ExitCode)"
    }
}
function Invoke-Mios([string]$Arguments, [bool]$Success = $true) {
    Write-Output "Portable runtime invoking: $Arguments"
    Finish-Mios (Start-Mios $Arguments) $Success
}
function Version-Path {
    $versions = @(Get-ChildItem -LiteralPath $root -Directory -Filter 'runtime-*')
    if ($versions.Count -ne 1) { throw 'Expected one inactive decoder cache version' }
    return $versions[0].FullName
}
function Assert-Hash([string]$File, [string]$Reference) {
    if ((Get-FileHash -LiteralPath $File -Algorithm SHA256).Hash -ne (Get-FileHash -LiteralPath $Reference -Algorithm SHA256).Hash) { throw 'Decoder file integrity differs from its verified source' }
}
$gui = $null
try {
    switch ($Case) {
        'startup' {
            foreach ($name in 'avutil-61.dll', 'avcodec-63.dll', 'd3d11.dll') { [IO.File]::WriteAllText((Join-Path $stage $name), 'Invalid adjacent DLL: must never be loaded') }
            Invoke-Mios '--runtime-check'
            $version = Version-Path
            foreach ($name in 'avutil-61.dll', 'avcodec-63.dll') { Assert-Hash (Join-Path $version $name) (Join-Path $build $name) }
            $other = Join-Path $build 'portable alternate location'
            New-Item -ItemType Directory -Force $other | Out-Null
            Copy-Item $exe (Join-Path $other 'mios.exe')
            $saved = $exe; $exe = Join-Path $other 'mios.exe'
            try { Invoke-Mios '--runtime-check' $true } finally { $exe = $saved }
            Invoke-Mios '--licenses'
        }
        'reuse' {
            Invoke-Mios '--runtime-check'
            $version = Version-Path
            $before = @(Get-ChildItem -LiteralPath $version -File | Sort-Object Name | ForEach-Object { $_.LastWriteTimeUtc.Ticks })
            Invoke-Mios '--runtime-check'
            $after = @(Get-ChildItem -LiteralPath $version -File | Sort-Object Name | ForEach-Object { $_.LastWriteTimeUtc.Ticks })
            if (Compare-Object $before $after) { throw 'Verified cached libraries were unnecessarily rewritten' }
        }
        'repair' {
            Invoke-Mios '--reset-decoder'; Invoke-Mios '--runtime-check'
            $version = Version-Path
            [IO.File]::AppendAllText((Join-Path $version 'avutil-61.dll'), 'Corrupted cache integrity fixture')
            Invoke-Mios '--runtime-check'
            Assert-Hash (Join-Path $version 'avutil-61.dll') (Join-Path $build 'avutil-61.dll')
        }
        'replacement' {
            $env:MIOS_TEST_DECODER = '1'
            Invoke-Mios '--reset-decoder'; Invoke-Mios '--runtime-check'
            $oldVersion = Version-Path
            $gui = Start-Process -FilePath $exe -WorkingDirectory $stage -WindowStyle Normal -PassThru
            $script:owned.Add($gui)
            if (-not $gui.WaitForInputIdle(3000)) { throw 'GUI did not acquire its runtime lease' }
            $custom = Join-Path $stage 'compatible replacement'
            New-Item -ItemType Directory -Force $custom | Out-Null
            foreach ($name in 'avutil-61.dll', 'avcodec-63.dll') {
                Copy-Item (Join-Path $build $name) (Join-Path $custom $name)
                [IO.File]::AppendAllText((Join-Path $custom $name), 'Non-executable PE overlay for replacement acceptance')
            }
            $util = (Get-FileHash (Join-Path $custom 'avutil-61.dll') -Algorithm SHA256).Hash
            $codec = (Get-FileHash (Join-Path $custom 'avcodec-63.dll') -Algorithm SHA256).Hash
            Invoke-Mios "--install-decoder `"$custom`" $('0' * 64) $codec" $false
            Invoke-Mios "--install-decoder `"$custom`" $util $codec"
            Invoke-Mios '--runtime-check'
            if (-not (Test-Path -LiteralPath $oldVersion)) { throw 'A running GUI lost its leased decoder cache' }
            Write-Output 'Closing GUI after decoder replacement while its original cache remains leased'
            if (-not $gui.CloseMainWindow()) { throw 'Close portable GUI failed' }
            Finish-Mios $gui; $gui = $null
            Invoke-Mios '--runtime-check'
            if (Test-Path -LiteralPath $oldVersion) { throw 'Inactive obsolete runtime cache was not removed' }
            Invoke-Mios '--reset-decoder'; Invoke-Mios '--runtime-check'
            $null = Version-Path
        }
        'concurrency' {
            $processes = @(1..4 | ForEach-Object { Start-Mios '--runtime-check' })
            foreach ($process in $processes) { Finish-Mios $process }
        }
        'links' {
            Invoke-Mios '--runtime-check'
            $version = Version-Path
            $saved = Join-Path $root 'saved-runtime'
            if (-not ([IO.Path]::GetFullPath($saved)).StartsWith(([IO.Path]::GetFullPath($root) + [IO.Path]::DirectorySeparatorChar), [StringComparison]::OrdinalIgnoreCase)) { throw 'Cache move escapes the application directory' }
            Move-Item -LiteralPath $version -Destination $saved
            try {
                $null = New-Item -ItemType Junction -Path $version -Target $stage
                try { Invoke-Mios '--runtime-check' $false }
                finally { Remove-Item -LiteralPath $version -Force }
            } finally { Move-Item -LiteralPath $saved -Destination $version }
            $library = Join-Path $version 'avutil-61.dll'; $backup = Join-Path $root 'saved-library.dll'
            Move-Item -LiteralPath $library -Destination $backup
            try {
                Copy-Item (Join-Path $build 'avutil-61.dll') (Join-Path $stage 'link-target.dll')
                $null = New-Item -ItemType HardLink -Path $library -Target (Join-Path $stage 'link-target.dll')
                try { Invoke-Mios '--runtime-check' $false }
                finally { Remove-Item -LiteralPath $library -Force }
            } finally { Move-Item -LiteralPath $backup -Destination $library }
            Invoke-Mios '--runtime-check'
        }
        'permissions' {
            Invoke-Mios '--runtime-check'
            $original = Get-Acl -LiteralPath $root
            $changed = Get-Acl -LiteralPath $root
            $rule = [Security.AccessControl.FileSystemAccessRule]::new([Security.Principal.SecurityIdentifier]::new('S-1-1-0'), 'Read', 'Allow')
            $changed.AddAccessRule($rule)
            try { Set-Acl -LiteralPath $root -AclObject $changed; Invoke-Mios '--runtime-check' $false }
            finally { Set-Acl -LiteralPath $root -AclObject $original }
            Invoke-Mios '--runtime-check'
        }
    }
    if ($watch.ElapsedMilliseconds -ge 16000) { throw 'Portable runtime acceptance exceeded its 16-second internal budget' }
    Write-Output "Portable runtime $Case passed in $($watch.ElapsedMilliseconds) ms"
} finally {
    foreach ($process in $script:owned) { if (-not $process.HasExited) { $process.Kill($true); $null = $process.WaitForExit(1000) } }
}
