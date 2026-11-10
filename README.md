# mios

A portable Windows app for mirroring compatible jailbroken iPhones and iPads, with hardware-accelerated video, system audio and mouse/touch control over USB or Wi-Fi.

Download **mios.exe** and **mios-roothide.deb** from the [latest preview](https://github.com/EscapeAltDelete/mios/releases/tag/v0.5.0).

1. Install the matching iOS package through Sileo in a compatible RootHide jailbreak environment (iOS17 or later).
2. Launch `mios.exe`. Choose USB or enter the device's Wi-Fi IPv4 address, then click **Connect**.
3. For first-time pairing, open **mios Pairing** on the device. Compare the codes and approve on both devices only when they match.

USB requires Apple's official Windows device software. Wi-Fi works independently. No SSH setup is required. Video, audio and display options are available in Settings; Ctrl+Alt+Esc immediately disables remote control until reconnection.

**v0.5.0 is a development preview.** Update both components together. Matching-runtime iPhone streaming, native edge padding and full device acceptance remain unverified. Keyboard forwarding is disabled and precise audio/video synchronization is unfinished. Future iOS compatibility is not guaranteed.

Third-party licences, exact dependency-source links and compatible decoder-library replacement instructions are in [THIRD-PARTY-NOTICES.txt](THIRD-PARTY-NOTICES.txt) and embedded in the downloads.
