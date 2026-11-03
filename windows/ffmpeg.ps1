param([Parameter(Mandatory=$true)][string]$VisualStudio)
$ErrorActionPreference = 'Stop'
$root = Join-Path $env:USERPROFILE 'Downloads/mios/ffmpeg'
$env:MIOS_FFMPEG = Join-Path $root 'install'
if (Test-Path (Join-Path $env:MIOS_FFMPEG 'bin/avcodec-63.dll')) { return }
New-Item -ItemType Directory -Force $root | Out-Null
$dependencies = @(
    @('ffmpeg-9.0.2.tar.xz', 'https://ffmpeg.org/releases/ffmpeg-9.0.2.tar.xz', '8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e'),
    @('make-4.4.1-3-x86_64.pkg.tar.zst', 'https://repo.msys2.org/msys/x86_64/make-4.4.1-3-x86_64.pkg.tar.zst', 'af0bdba17f06fe037f0194069adaa31a8fe45f1a11381501896aea1fae37bd5d'),
    @('nasm-3.01-win64.zip', 'https://www.nasm.us/pub/nasm/releasebuilds/3.01/win64/nasm-3.01-win64.zip', 'e0ba5157007abc7b1a65118a96657a961ddf55f7e3f632ee035366dfce039ca4')
)
foreach ($dependency in $dependencies) {
    $file = Join-Path $root $dependency[0]
    Invoke-WebRequest $dependency[1] -OutFile $file
    if ((Get-FileHash $file -Algorithm SHA256).Hash.ToLowerInvariant() -ne $dependency[2]) { throw 'Dependency source hash mismatch' }
}
& tar -xf (Join-Path $root 'ffmpeg-9.0.2.tar.xz') -C $root
if ($LASTEXITCODE) { throw 'FFmpeg extraction failed' }
Expand-Archive (Join-Path $root 'nasm-3.01-win64.zip') -DestinationPath $root -Force
$env:MIOS_FFMPEG_ROOT = $root
$env:MIOS_FFMPEG_SCRIPT = (Resolve-Path windows/ffmpeg.sh).Path
$env:MIOS_VS = $VisualStudio
& cmd.exe /d /c 'call "%MIOS_VS%\VC\Auxiliary\Build\vcvars64.bat" -vcvars_ver=14.44 10.0.26100.0 && C:\msys64\usr\bin\bash.exe "%MIOS_FFMPEG_SCRIPT%"'
if ($LASTEXITCODE) { throw 'Pinned FFmpeg build failed' }
