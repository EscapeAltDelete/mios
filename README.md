# mios

Native hardware video, optional system audio and touch control from compatible jailbroken iOS devices to Windows. One portable Windows executable; one RootHide package.

## v0.5 development

The current package targets64-bit RootHide environments on iOS17or later with the required native display-writeback, VideoToolbox and HID interfaces. There is no model allowlist. A future OS that removes those interfaces, or hardware without a compatible H.264/HEVC encoder/decoder, requires additional engineering rather than an invented capability. SDR hardware video remains the supported colour pipeline.

## v0.4.2 development preview

Short real-device Wi-Fi checks using an explicitly pre-enrolled development fixture demonstrated displayed hardware-decoded video, actual overlay dragging/tapping, default control, default audio with Windows playback submission, unauthorized-client rejection and temporary-service cleanup. The fixture does not establish first-time pairing or package installation. Detailed evidence stays local.

The new service uses direct Apple USBMux with TLS for USB. Wi-Fi video and audio use independent DTLS-SRTP/UDP sessions; ordered input and session management use separate TLS connections. Production does not invoke SSH or a forwarding relay. OpenSSL and libsrtp provide the cryptographic protocols. Video uses RFC6184 H.264 or RFC7798 HEVC fragmentation with authenticated frame metadata in an RTP extension. Reassembly retains one access unit, rejects incomplete/dependent frames after loss, and requests a new keyframe. Audio uses a separate dynamic RTP payload for the existing stereo48kHz float PCM blocks.

## Installation and use

1. Install the matching `mios-roothide.deb` through Sileo on the supported RootHide bootstrap. The package installs and starts the native service when the jailbreak is active. Install updates through the package manager too.
2. Launch `mios.exe` on Windows11 with a compatible D3D11 hardware decoder. Application libraries are embedded and prepared automatically; no installer or manual DLL extraction is required.
3. Choose USB, or choose Wi-Fi and enter the device's IPv4 address. Click **Connect**.
4. On first pairing, keep the Windows code window open, then open **mios Pairing** on the iPad and tap **Check for pairing request**. Compare every character of both codes and approve on both devices only if they match. Subsequent connections use the saved peer identity automatically.

USB requires Apple's official Windows device/mux service, available through [Apple Devices](https://support.apple.com/guide/devices-windows/welcome/windows). mios does not bundle, install or replace Apple USB drivers. Wi-Fi works independently of Apple USB software. The service listens on TCP49177; authenticated media sessions negotiate their UDP ports. Do not expose the service to the public Internet.

Remote touch control and system audio start automatically on every authenticated connection; neither has an on/off checkbox or persisted disable flag. The application attempts one automatic restart if a connection unexpectedly ends, then reports a persistent failure rather than retrying without limit. Tap by clicking, long-press by holding, swipe by dragging, or use the wheel for a touch drag. **Ctrl+Alt+Escape** immediately disables remote input for the current session; reconnect to re-enable it. Input loss has a ten-second maximum touch lease. Audio failures are reported independently and do not stop video or remote control. Audio volume, mute and Windows playback-device preferences remain available.

## Portable dependencies and licences

FFmpeg9.0.2 D3D11VA DLLs are embedded, SHA256-verified, extracted once to a protected per-user versioned cache and loaded through controlled native DLL paths. Preparation never occurs in the video path. OpenSSL3.5.9 and libsrtp2.8.1 are statically linked under their Apache2.0/BSD licences; notices are included in both distributions.

To replace compatible LGPL decoder libraries, prepare a directory containing `avutil-61.dll` and `avcodec-63.dll`, calculate their SHA256 digests, then run `mios.exe --install-decoder DIRECTORY AVUTIL_SHA256 AVCODEC_SHA256`. Replacement is explicit, user-authorized and subject to the same private-cache, ABI and safe-loading checks. Use `--reset-decoder` to restore the bundled libraries. The matching source, build recipe, LGPL notices and relinking instructions are linked from the tagged repository revision; the corresponding FFmpeg 9.0.2 source is available from the FFmpeg project. Only the executable and the RootHide package are explicit binary release assets, and no runtime download is required.

## Build and validation
