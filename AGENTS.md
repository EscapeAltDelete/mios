# mios development rules

## Scope and engineering

Build native Windows mirroring/control and the matching RootHide iOS service. Discover display geometry, encoder/decoder modes and input capabilities at runtime; never gate support on a particular device model or physical screen size. Preserve the distinction between compositor render buffers, visible pixels and encoded padding.

- Minimal code, maximum functionality. Never trade correctness or required functionality for fewer lines.
- No unnecessary abstractions, dependencies, duplicated state, redundant operations, placeholders or fallback pipelines.
- Research official documentation and proven implementations before major technical decisions. Respect licences; do not copy unnecessary complexity.
- Use native APIs and hardware acceleration directly. Pursue safe zero-copy with actual ownership and producer/consumer synchronization.
- Keep video latency and fidelity first. Audio and authenticated input remain independent of video backpressure.
- Minimize allocations, copies, conversions, buffering, CPU/GPU work and thread switching. Keep expensive diagnostics opt-in and outside critical paths.
- Event-driven production code only: no arbitrary sleeps, polling loops, forced frame pacing or artificial jitter buffers.
- Handle real external inputs and failures accurately. Prevent races, leaks, deadlocks, stale input and resource-lifetime errors.
- Maintain one authoritative state, idiomatic style and comments only for non-obvious decisions or invariants. Every line must serve a purpose.
- Require matching Windows and iOS components. Maintain one current protocol and credential schema; do not add legacy acceptance or state migration paths. Preserve existing current-format pairing records across ordinary updates.
- Treat a retained IOSurface as a reference, not proof of immutable completed pixels. Preserve safe synchronization and the working baseline until a replacement is verified.

USB uses direct USBMux with authenticated TLS. Wi-Fi media uses independent DTLS-SRTP/UDP sessions; ordered input and management use separate authenticated TLS. No production SSH, forwarding relays, unauthenticated privileged endpoints, silent media fallbacks or bundled Apple USB drivers. Pairing requires matching verification codes and approval on both ends; store independent protected peer identities and support revocation.

Remote control and audio default on after authorization and fail independently. Input must release touches, keys and Home on cancellation, focus loss or disconnect. Right-click uses native HID consumer Home down/up, not a text-navigation key or keyboard shortcut. Keep emergency control disable available. Do not advertise unverified capabilities or compatibility with unavailable future platform interfaces.

## GitHub, privacy and storage

Work only on main. Use the EscapeAltDelete GitHub account and escapealtdelete with the account noreply address for Git author/committer. Commit and push each coherent change and verify the remote SHA. Preserve published tags and binary assets; do not rewrite history for cosmetic cleanup.

The repository contains production source, essential build/CI tests, dependencies, minimal documentation and licences. Never commit or upload personal device addresses, identifiers, inventories, pairing credentials, captures, recordings, logs, dumps, device-derived fixtures or encrypted copies of such material. Delete private material rather than treating encryption as repository cleanup. Generated public CI test media and temporary test identities must be unrelated to any personal device.

Keep host-side research, diagnostics, measurements, results, temporary tools and checkouts under ~/Downloads/mios. Copy useful material there and verify the backup before removing it from GitHub. Production builds must not depend on those excluded files. No persistent development artifacts belong on physical devices.

## Builds and tests

All compilation, automated validation, packaging and release generation run through GitHub Actions with pinned actions and toolchains. Automated tests run exclusively on GitHub-hosted runners. They use generated media, loopback networking and temporary test identities; they must not connect to personal devices, use self-hosted runners or receive device credentials.

Every individual test, benchmark or diagnostic invocation must finish within 20 seconds INCLUDING setup and cleanup. Enforce an external deadline with cleanup time reserved and terminate owned processes on timeout. Never split an endurance test into segments to evade the limit. Compilation, dependency builds and packaging may take longer.

Exercise real shared protocol/codec code with reproducible software fixtures. Measure latency stages separately and report sample count, median, p95, p99 and worst case where meaningful. CI software timings are not device capture latency, hardware GPU performance, network-path latency or physical display scanout. Do not claim long-term stability from short tests or improvements without comparative evidence. Separate correctness gates from noisy hosted-runner performance observations.

Keep generated reports and media out of Git commits. CI may produce temporary outputs and concise software-only summaries; no device evidence is uploaded. Required behavioral tests, security checks and legitimate error handling must survive repository cleanup.

## Distribution

Build one portable Windows mios.exe with securely embedded decoder libraries, plus matching mios-roothide.deb. Use protected per-user versioned caches, SHA-256 verification, controlled DLL loading, safe extraction/reuse and cache cleanup. Keep preparation outside video processing. Provide compatible LGPL library replacement, notices and corresponding-source/build instructions. No manual DLL extraction, installer or ordinary-use administrator elevation.

The RootHide package provides a launchd-managed native service and a lightweight foreground pairing app. Avoid unnecessary injection frameworks or background UI. Preserve clean install, upgrade, removal, service lifecycle and input cleanup.

Publish development previews from successful hosted CI builds of the exact main commit. Hardware acceptance is not a publication prerequisite. When explicitly requested to publish, prepare the unpublished version and release notes, then push a commit with the exact message `Publish mios preview`. Publication runs only after that main-branch push passes hosted CI. Ordinary commits never publish. Publish only accurate claims and distinguish software CI checks from independently established hardware acceptance. Release notes should be concise, without duplicate titles or personal testing narratives. Keep released binary assets immutable and permanently available.
