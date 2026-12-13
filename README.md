# mios

A portable Windows app for mirroring compatible jailbroken iPhones and iPads, with hardware-accelerated video, system audio and mouse/touch control over USB or Wi-Fi.

Download **mios.exe** and **mios-roothide.deb** from the [latest preview](https://github.com/EscapeAltDelete/mios/releases/tag/v0.5.4).

1. Install the matching iOS package through Sileo in a compatible RootHide jailbreak environment (iOS17 or later).
2. Launch `mios.exe`. Choose **USB** and select an attached device, or choose **Wi-Fi** and enter the device's IPv4 address. Click **Connect**.
3. For first-time pairing, open **mios Pairing** on the device. Compare the codes and approve on both devices only when they match.

USB requires Apple's official Windows device software. Wi-Fi works independently. No SSH setup is required. Video, audio and display options are available in Settings; Ctrl+Alt+Esc immediately disables remote control until reconnection.

Right-click the window title bar and choose **New session** to open another independent mirror window. USB devices are discovered automatically. Press **F11** for borderless monitor fullscreen and **Esc** or **F11** to return to the window.

Use the wheel or a two-finger scroll over the mirror to scroll remotely. A Windows pinch gesture sends two touches to the iOS app under the pointer. Zoom is available in views that support pinch-to-zoom on the device.

Third-party licences, exact dependency-source links and compatible decoder-library replacement instructions are in [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) and embedded in the downloads.
