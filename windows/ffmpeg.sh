#!/usr/bin/env bash
set -euo pipefail
root=$(cygpath -u "$MIOS_FFMPEG_ROOT")
# MSYS also provides link.exe; use the selected MSVC linker explicitly.
export PATH="$(cygpath -u "$VCToolsInstallDir")/bin/Hostx64/x64:$root/nasm-3.01:/usr/bin:$PATH"
/usr/bin/pacman -U --noconfirm "$root/make-4.4.1-3-x86_64.pkg.tar.zst"
cd "$root/ffmpeg-9.0.2"
./configure --prefix="$root/install" --toolchain=msvc --arch=x86_64 --target-os=win64 \
    --ld=link.exe --disable-everything --disable-autodetect --disable-programs \
    --disable-doc --disable-network --disable-debug --disable-static --enable-shared \
    --disable-avformat --disable-avfilter --disable-avdevice --disable-swscale --disable-swresample \
    --enable-avcodec --enable-avutil --enable-decoder=h264,hevc \
    --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2 --enable-d3d11va --enable-w32threads \
    --disable-gpl --disable-nonfree --extra-cflags=-MT
# Upstream selects the shared DXVA objects through the legacy flags; mios accepts only D3D11 HW_DEVICE_CTX output.
/usr/bin/make -r -j6
/usr/bin/make -r install
