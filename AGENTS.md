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

Prefer GitHub Copilot subagents operating under the separate Student allowance for independent research, codebase exploration, straightforward implementation, test preparation and review when delegation reduces Codex usage. Run independent tasks in parallel when useful. Require concise, evidence-based results and avoid duplicated work. The main agent retains responsibility for architectural decisions, correctness, integration and final verification. Do not delegate trivial tasks when coordination costs exceed the savings.

## GitHub, privacy and storage

Work only on main. Use the EscapeAltDelete GitHub account and escapealtdelete with the account noreply address for Git author/committer. Commit and push each coherent change and verify the remote SHA. Preserve published tags and binary assets; do not rewrite history for cosmetic cleanup.

The repository contains production source, essential build/CI tests, dependencies, minimal documentation and licences. Never commit or upload personal device addresses, identifiers, inventories, pairing credentials, captures, recordings, logs, dumps, device-derived fixtures or encrypted copies of such material. Delete private material rather than treating encryption as repository cleanup. Generated public CI test media and temporary test identities must be unrelated to any personal device.

Keep host-side research, diagnostics, measurements, results, temporary tools and checkouts under ~/Downloads/mios. Copy useful material there and verify the backup before removing it from GitHub. Production builds must not depend on those excluded files. No persistent development artifacts belong on physical devices.

## Builds and tests

All compilation, automated regression tests, software validation, packaging and release generation run exclusively on GitHub-hosted Actions runners with pinned actions and toolchains. Do not build locally or use self-hosted runners.

Physical hardware testing is explicitly permitted when real-world measurements are required. Use the user's authorized Windows computer and iOS devices to test GitHub-built artifacts, measure performance, investigate latency, verify hardware acceleration and validate actual USB and Wi-Fi behavior. Automated local hardware diagnostics and benchmarks are permitted. They supplement hosted CI rather than replace it.

Keep device credentials, physical measurements and diagnostic results local. Never grant GitHub runners access to personal devices or upload personal device evidence. Remove temporary instrumentation and device artifacts after testing.

Every individual test, benchmark or diagnostic invocation must finish within 20 seconds, including setup and cleanup, unless the user explicitly authorizes a longer test. Enforce external deadlines and terminate owned processes on timeout. Compilation, dependency builds and packaging may take longer.

Every test must serve a specific purpose. Stop as soon as sufficient evidence exists to accept or reject a change. Do not repeat equivalent tests or continue collecting data without reason. Prioritize implementing verified improvements.

Exercise real shared protocol and codec code with reproducible software fixtures. Report sample count, median, p95, p99 and worst case where meaningful. Distinguish hosted software measurements from physical hardware performance. Do not claim improvements or stability without supporting evidence.

Keep generated reports and media out of Git commits. Required behavioral tests, security checks and legitimate error handling must survive repository cleanup.

## Distribution

Build one portable Windows mios.exe with securely embedded decoder libraries, plus matching mios-roothide.deb. Use protected per-user versioned caches, SHA-256 verification, controlled DLL loading, safe extraction/reuse and cache cleanup. Keep preparation outside video processing. Provide compatible LGPL library replacement, notices and corresponding-source/build instructions. No manual DLL extraction, installer or ordinary-use administrator elevation.

The RootHide package provides a launchd-managed native service and a lightweight foreground pairing app. Avoid unnecessary injection frameworks or background UI. Preserve clean install, upgrade, removal, service lifecycle and input cleanup.

Publish development previews from successful hosted CI builds of the exact main commit. Hardware acceptance is not a publication prerequisite. When explicitly requested to publish, prepare the unpublished version and release notes, then push a commit with the exact message `Publish mios preview`. Publication runs only after that main-branch push passes hosted CI. Ordinary commits never publish. Publish only accurate claims and distinguish software CI checks from independently established hardware acceptance. Release notes should be concise, without duplicate titles or personal testing narratives. Keep released binary assets immutable and permanently available.
