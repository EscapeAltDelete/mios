# mios 0.4

Native-service migration candidate. **Not released: essential hardware smoke acceptance is pending.**

The new architecture removes production SSH and local forwarding relays. Install `mios-roothide.deb` through Sileo, launch the portable `mios.exe`, select USB or enter the Wi-Fi address, compare the full pairing code on both screens and approve once. Saved identities authenticate subsequent connections.

USB connects directly through Apple USBMux with TLS. Wi-Fi video and audio use separate DTLS-SRTP/UDP sessions. Reliable input and session control remain independent of media delivery. Audio and control default on; audio initialization failures are reported independently. Mouse taps, holds, drags and wheel-to-touch mapping are included; keyboard forwarding remains disabled. Ctrl+Alt+Escape disables control immediately.

Apple USB software remains an external prerequisite and is not bundled or installed. A/V synchronization, broad-device compatibility and performance optimization are unfinished. No best-in-class latency, zero-interference or endurance claims are made. Every individual smoke test must finish within20seconds including setup and cleanup. Existing releases are immutable.

Hardware installation, first pairing, direct USB video, Wi-Fi video, actual touch/wheel behavior, default audio state, unauthorized-access rejection and final-package cleanup must be demonstrated before publishing this release. Compilation alone does not establish these results.
