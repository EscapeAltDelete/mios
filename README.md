# mios

Hardware-accelerated iOS mirroring, audio and control on Windows over USB or Wi-Fi.

[Download](https://github.com/EscapeAltDelete/mios/releases) · [Licences](THIRD-PARTY-NOTICES.txt)

Install the matching RootHide package (iOS 17+) via Sileo. Run `mios.exe`, choose a device and connect. Approve matching pairing codes on both devices. USB requires Apple's Windows device software.

After connecting, choose **Settings → Video → Codec → PyroWave** and click **Apply**. The option appears when Metal encoding and Direct3D 12 decoding with shared Direct3D 11 output are available. Each frame is independent and uses a fixed byte budget. Start with the lower bitrate or reduce resolution if the link cannot keep up. Select H.264 or HEVC to switch back.

F11: fullscreen · Esc: exit fullscreen · Ctrl+Alt+Esc: disable control. Title-bar menu: new session.
