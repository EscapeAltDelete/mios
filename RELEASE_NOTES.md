# mios 0.4

Primary downloads:

- **mios.exe** ? one portable Windows x64 application with its decoder libraries embedded.
- **mios-roothide.deb** ? the native RootHide iPad service package.

Production SSH and forwarding relays have been removed. The implementation uses direct USBMux/TLS for USB, independent DTLS-SRTP/UDP sessions for Wi-Fi video and audio, and a separate authenticated ordered input channel. Control and audio default on. The service includes on-device pairing approval, saved peer identities, revocation, touch-release safety and native startup/shutdown handling. Keyboard forwarding remains disabled.

**Unfinished/unverified:** installation and automatic startup through Sileo; direct USB streaming; first-time pairing and end-user setup; wheel gestures; automatic recovery across link loss; broad-device/orientation compatibility; acoustic audio verification and A/V synchronization. An unprivileged temporary service returned a pairing rejection during testing. The intended installed root service has not been accepted, so the rejection's cause is unresolved. No authentication bypass or production SSH fallback is provided. No endurance, best-in-class latency, complete acceptance or zero-interference claim is made.

Installation target: install the Debian package through Sileo on the supported RootHide bootstrap; launch the EXE, select USB or enter the Wi-Fi IPv4 address, and compare the full verification code before approving pairing. This setup path remains unverified in this preview. USB requires official Apple device software installed separately; mios does not bundle or install Apple USB drivers. See README for prerequisites, controls and compatible LGPL decoder replacement.

The existing published v0.1, v0.2 and v0.3 assets and tags are preserved. FFmpeg corresponding source and licence materials are supporting compliance downloads, not runtime requirements. Checksums and matching-build provenance follow below.
