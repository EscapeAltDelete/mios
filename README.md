# mios

The capture path shares the writeback allocation with the encoder without an application frame copy. This does not intercept the existing physical scanout surface or eliminate the writeback operation. Retaining an IOSurface alone does not freeze producer pixels. Three producer buffers, two consumer credits, native encoder synchronization and GPU completion acknowledgements govern reuse. Capture skips new arrivals before encoding when credits are exhausted, preserving encoded dependencies.

Source colour metadata accompanies every frame for explicit validation against decoded colour tags. The supported capture format is video-range NV12 with BT.709 primaries/matrix and sRGB or BT.709 transfer. Capture rejects unsupported metadata or transfer changes within a stream; Windows validates the description before GPU conversion. This is an SDR path, without HDR tone mapping.

## Build

The production build downloads hash-pinned FFmpeg and NASM sources/tools using the checked-in build scripts and specified platform toolchains. FFmpeg is dynamically linked under LGPL-2.1-or-later; see [third-party notices](THIRD-PARTY-NOTICES.txt). Research, device configuration, credentials, captures, benchmarks and reports belong exclusively under `~/Downloads/mios` on the development host and are not build dependencies.

## Development application

Extract the complete Windows ZIP and keep its decoder DLLs beside `mios.exe`. The application does not require the Microsoft Store HEVC extension.

Windows 11, a hardware D3D11 decoder, Windows OpenSSH Client, and a previously enrolled SSH key with a trusted `known_hosts` entry are required. USB additionally requires Apple's device/mux service. The target bootstrap must provide SSH, `jbroot`, `ldid` and `fastPathSign`. Do not disable host-key verification or store passwords in configuration files.

Open **Settings** and choose USB or local network, the device address, SSH account, enrolled private-key file and trusted-host file. These remain in the host's `~/Downloads/mios/settings.ini`; private-key contents are never stored there. Click **Connect**. The application installs its matching signed capture runtime under the device account's `Library/mios`, removes installation staging files, queries capabilities and opens the stream. Ordinary use requires no Python or manual SSH commands.

Stream controls become available after capability discovery and Windows decoder negotiation. The hardware-validated target modes are H.264/HEVC, native/1440 x 1080/960 x 720, 30/60 fps and 10/20/40 Mbps. Bitrate changes update the current encoder; other stream changes cross an ordered consumption boundary within the existing connection. These are streaming dimensions, not physical display-mode changes. Connection changes take effect on reconnect.

The capture service waits for the initial mode request before creating its encoder or starting display capture. The first control message must be a complete `MIOS_CONSUMER_MODE` request within the connection's 15-second liveness deadline.

**F11** toggles fullscreen; **Escape** leaves fullscreen. Display rotation is relative to the source orientation. Fit preserves aspect ratio; Fill deliberately stretches the image. The four measured source transforms are 0, 3, 4 and 7; other transforms fail explicitly. Output dimensions swap between portrait and landscape. Protected-content behavior, broader USB/LAN lifecycle, repeated HEVC decoder cleanup and mixed-DPI/theme behavior still require acceptance testing. Every individual hardware test is capped at 20 seconds, including cleanup. Short independent tests do not establish long-term memory stability or endurance.

## Source and validation

The implementation uses platform APIs directly. Technical references include Microsoft documentation on [overlapped pipes](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-server-using-overlapped-i-o), [restricted process-handle inheritance](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute), and [DXGI flip presentation](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model). Foundation Sunshine was studied as a technical reference; its source is not incorporated. See [LICENSE](LICENSE) and [AGENTS.md](AGENTS.md).
