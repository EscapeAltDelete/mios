# mios

Native iPad-to-Windows mirroring. [Download the mios 0.3 control preview](https://github.com/EscapeAltDelete/mios/releases/tag/v0.3). The [0.2 audio preview](https://github.com/EscapeAltDelete/mios/releases/tag/v0.2) and [original 0.1 preview](https://github.com/EscapeAltDelete/mios/releases/tag/v0.1) remain available unchanged. Download only **mios.exe**; the other assets provide checksums, build provenance, licences and corresponding FFmpeg source.

The 0.2 preview adds optional system/application playback audio under **Settings > Audio**, with independent enable, volume, mute and Windows playback-device selection. It uses a native processing-only system tap and event-driven WASAPI over a separate authenticated connection; it does not activate microphone recording or change the iPad's playback volume. Stereo 48 kHz float PCM preserves the captured samples and uses 3.072 Mbps before transport overhead; Windows performs native endpoint conversion where required. Capture starts only after playback initialization. A/V synchronization, protected-audio coverage and new USB audio operation are not release-accepted. The 0.3 preview adds explicitly enabled mouse control through a separate authenticated connection. This is an incremental preview, not the completed audio/video/control milestone.

Development continues on `main`. Published preview assets and tags remain unchanged.

The capture path shares the writeback allocation with the encoder without an application frame copy. This does not intercept the existing physical scanout surface or eliminate the writeback operation. Retaining an IOSurface alone does not freeze producer pixels. Three producer buffers, two consumer credits, native encoder synchronization and GPU completion acknowledgements govern reuse. Capture skips new arrivals before encoding when credits are exhausted, preserving encoded dependencies.

Source colour metadata accompanies every frame for explicit validation against decoded colour tags. The supported capture format is video-range NV12 with BT.709 primaries/matrix and sRGB or BT.709 transfer. Capture rejects unsupported metadata or transfer changes within a stream; Windows validates the description before GPU conversion. This is an SDR path, without HDR tone mapping.

## Build

The production build downloads hash-pinned FFmpeg and NASM sources/tools using the checked-in build scripts and specified platform toolchains. FFmpeg is dynamically linked under LGPL-2.1-or-later; see [third-party notices](THIRD-PARTY-NOTICES.txt). Research, device configuration, credentials, captures, benchmarks and reports belong exclusively under `~/Downloads/mios` on the development host and are not build dependencies.

## Installation and use

Launch the single portable `mios.exe`. It embeds both decoder DLLs, the matching iPad runtime and licences. No application installer or separate DLL download is required. The Microsoft Store HEVC extension is not required.

At startup, SHA-256 checks validate the embedded components and cached libraries. Libraries are extracted once into a private, content-versioned directory under `~/Downloads/mios/application`, then loaded by absolute path with system-only dependency lookup. Verified files remain locked against modification for their entire loaded lifetime. A private extraction lock coordinates simultaneous starts; unused versions are removed only when no process leases them. Damaged bundled files are replaced safely. Dependency preparation never runs during streaming.

Compatible LGPL libraries can be installed explicitly using `mios.exe --install-decoder <directory> <avutil SHA-256> <avcodec SHA-256>`. The directory must contain `avutil-61.dll` and `avcodec-63.dll`; obtain their SHA-256 values with PowerShell `Get-FileHash`. mios verifies both supplied hashes and the required ABI before selecting a private copy for subsequent launches. Replacement files are never silently substituted with bundled libraries. `mios.exe --reset-decoder` restores the bundled selection. `mios.exe --licenses` writes the embedded application and FFmpeg licence texts to standard output. FFmpeg source and build instructions accompany the release separately and are not runtime downloads.

Windows 11, a hardware D3D11 decoder, Windows OpenSSH Client, and a previously enrolled SSH key with a trusted `known_hosts` entry are required. USB additionally requires Apple's device/mux service. The target bootstrap must provide SSH, `jbroot`, `ldid` and `fastPathSign`. Do not disable host-key verification or store passwords in configuration files.

Open **Settings** and choose USB or local network, the device address, SSH account, enrolled private-key file and trusted-host file. These remain in the host's private `~/Downloads/mios/application/settings.ini`; private-key contents are never stored there. Existing development preferences are migrated once from `~/Downloads/mios/settings.ini`. Click **Connect**. The application installs its matching signed capture runtime under the device account's `Library/mios`, removes installation staging files, queries capabilities and opens the stream. Ordinary use requires no Python or manual SSH commands.

Stream controls become available after capability discovery and Windows decoder negotiation. The hardware-validated target modes are H.264/HEVC, native/1440 x 1080/960 x 720, 30/60 fps and 10/20/40 Mbps. Bitrate changes update the current encoder; other stream changes cross an ordered consumption boundary within the existing connection. These are streaming dimensions, not physical display-mode changes. Connection changes take effect on reconnect.

The capture service waits for the initial mode request before creating its encoder or starting display capture. The first control message must be a complete `MIOS_CONSUMER_MODE` request within the connection's 15-second liveness deadline.

**F11** toggles fullscreen; **Escape** leaves fullscreen. Display rotation is relative to the source orientation. Fit preserves aspect ratio; Fill deliberately stretches the image. The four measured source transforms are 0, 3, 4 and 7; other transforms fail explicitly. Output dimensions swap between portrait and landscape. USB/LAN reconnect, transport failure recovery, repeated HEVC decoder reconfiguration and all advertised codec/resolution/FPS/bitrate combinations have passed targeted hardware tests. Protected-content behavior, mixed-DPI/theme coverage and behavior after restarting Windows remain unverified. Every individual hardware test is capped at 20 seconds, including cleanup. Short independent tests do not establish long-term memory stability or endurance.

## Mouse control preview

Connect video, enable **Control**, then click the mirrored image to tap. Hold the left button for a long press; drag to swipe or scroll. Control is disabled by default and is not restored automatically after reconnect. **Ctrl+Alt+Escape** disables control immediately. Focus loss, capture loss, display reconfiguration and disconnect release this session's injected contacts. Control has its own authenticated connection, bounded event queue and native virtual digitizer; it does not wait for video acknowledgements.

## Source and validation

The implementation uses platform APIs directly. Technical references include Microsoft documentation on [overlapped pipes](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-server-using-overlapped-i-o), [restricted process-handle inheritance](https://learn.microsoft.com/en-us/windows/win32/api/processthreadsapi/nf-processthreadsapi-updateprocthreadattribute), and [DXGI flip presentation](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model). Foundation Sunshine was studied as a technical reference; its source is not incorporated. See [LICENSE](LICENSE) and [AGENTS.md](AGENTS.md).
