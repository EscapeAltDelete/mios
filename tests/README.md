# Hosted regression tests

All automated cases use GitHub-hosted runners. No personal device, address, capture, pairing identity or encrypted device-derived fixture is used.

The generated-media cases encode a moving mathematical YUV pattern as H.264 and HEVC with a pinned test-only software toolchain. Real shared DTLS-SRTP code packetizes, authenticates and reassembles the access units, including bounded modeled packet reordering. The bundled FFmpeg decoder runs explicitly in software mode and must preserve every frame, timestamp, colour tag and decoded pixel against an independent reference. Existing protocol cases cover injected loss, tampering and replay rejection.

Job summaries report actual CPU packetization, reassembly and software decode timing distributions, process memory, and generated-clip PSNR. These are software regression observations, not device capture/encoding performance, real-link jitter, hardware decoding, GPU presentation or physical display latency. Hosted machines vary, so timing numbers are reported rather than used as brittle fixed-speed gates. Pixel equality, continuity, authentication and correct cleanup are hard failures.

Each fixture-generation and media-test invocation has an external deadline below20seconds including setup and cleanup. Generated media and reports are temporary CI outputs, never committed. The privacy gate rejects private identifiers, device artifacts, self-hosted runners and device secrets in tracked source.
