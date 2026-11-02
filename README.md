# mios

Native IOSurface capture investigation. The current executable is a research probe, not a claim of a production-safe compositor capture component. Its lifetime test distinguishes a retained allocation from an immutable completed frame.

The current development objective is the complete mios 0.1 mirroring application. Encoding and Windows runtime components are being validated against actual hardware before application integration and release. No complete application or v0.1 release is claimed by these probes.

The probe opens the target display's IOKit service and requests the displayed layer's IOSurface Mach right. It imports that existing surface into Metal and performs a lossless BGRA readback for host export. Acquisition, producer reuse, GPU completion and host export are separate concerns. No compositor render is requested by this path.

Builds run in GitHub Actions using the pinned workflow and Xcode toolchain. Device inspection and tests run directly from the local host. All development files and results reside under `~/Downloads/mios`; device connection details and SSH keys reside in its protected `credentials` directory. GitHub operations use EscapeAltDelete, and commits use `escapealtdelete` with its GitHub noreply address.

From the checkout at `~/Downloads/mios/repo`, run:

```powershell
python scripts/github_build.py
python scripts/run_probe.py <build_id>
python scripts/run_probe.py <build_id> --verify-lease
python scripts/run_probe.py <build_id> --inspect-api
python scripts/run_probe.py <build_id> --writeback
python scripts/run_probe.py <build_id> --writeback --verify-copy
python scripts/run_probe.py <build_id> --writeback --frames 600
python scripts/run_probe.py <build_id> --writeback --frames 120 --verify-copy
python scripts/run_probe.py <build_id> --writeback --frames 120 --gpu-consumer
python scripts/run_probe.py <build_id> --writeback --frames 30 --gpu-consumer --verify-copy
python scripts/run_probe.py <build_id> --writeback --frames 12 --gpu-consumer --verify-copy --gpu-delay-ms 50
python scripts/run_probe.py <build_id> --inspect-encoder
python scripts/run_probe.py <build_id> --encode-test 120
python scripts/run_probe.py <build_id> --encode-test 120 --copy-input
python scripts/run_probe.py <build_id> --encode-test 120 --inflight 2 --low-latency
python scripts/run_probe.py <build_id> --encode-test 120 --inflight 2 --capture-format nv12
python scripts/run_probe.py <build_id> --encode-test 120 --codec hevc --output-height 1080 --fps 30 --bitrate 20000000
python scripts/run_probe.py <build_id> --trace-status
python scripts/run_probe.py <build_id> --trace-fences
```

The build command downloads the CI executable and provenance to the host, then deletes the GitHub run, logs and artifacts. The device command verifies the executable's hash, signs it using the installed RootHide tools, executes it over authenticated SSH, streams its pixels and diagnostics to the host, and removes its temporary device files. The host requires Python, Paramiko, a stored EscapeAltDelete Git credential, and the already-enrolled dedicated SSH identity. `credentials/device.json` supplies `host` and `username`; credentials and device information belong exclusively on the host.

Each result directory contains native layout metadata, BGRA bytes, a SHA-256 digest, tested entitlements, CI provenance, process diagnostics and cleanup status. The BGRA layout follows the original surface orientation. Presentation rotation is a separate pixel permutation; it must not be mistaken for a different native storage layout or silently applied to the captured data.

`--verify-lease` reads pixels before and after display-buffer turnover while retaining the original surface right. It fails on changed held pixels or inconclusive turnover. Use an ordinary app transition during that test. A returned surface ID or a successful still-frame export alone is insufficient evidence of safe producer reuse or complete multi-plane display output.

`--inspect-api` exports bounded code bytes from the process's loaded graphics entry points, display power state and displayed-layer metadata through the native framebuffer API. It does not invoke unverified accelerator operations. Inspection output remains on the host alongside the device diagnostics. Capture accepts `--layer 0`, `1`, `2` or `3` for explicit investigation of a display plane; it defaults to layer 0. It does not automatically select or combine planes, or establish that a particular plane contains the complete display.

`--writeback` explicitly selects the native uncompressed display writeback investigation. It requests BGRA at native dimensions with two source buffers and the native option to include private content, imports the delivered IOSurface into Metal and copies the first frame into one owned shared buffer before completing the callback. Export starts after GPU completion and capture shutdown. The code performs no shader rendering, scaling or color conversion. Native orientation flags and the source presentation timestamp accompany the original pixel layout. Evidence about native composition, synchronization and content coverage remains on the host.

`--writeback --verify-copy` compares two reads within one GPU submission, then checks snapshot integrity after subsequent frames with advancing presentation timestamps. Hashing, the comparison buffer and property diagnostics are confined to this experiment. Matching reads alone do not prove producer completion or full-display atomicity. A test with insufficient frame production fails explicitly. Source buffers can be reused, so surface-ID changes are diagnostic rather than the sole frame-production check.

Writeback metadata separates initialization (`setup_ns`), capture start to the first ready callback (`frame_ready_ns`), CPU wall time for GPU submission and completion (`copy_ns`), and Metal's completed command execution interval (`gpu_execution_ns`). `acquire_ns` retains the total initialization-through-owned-snapshot time. These one-shot timings exclude capture shutdown and host export; diagnostic captures perform two blits rather than the normal single blit. They do not establish sustained frame rate or compositor writeback cost. Only numeric presentation timestamps are accepted.

Adding `--verify-copy` compares two GPU reads and hashes each captured frame to distinguish unique pixels from repeated content. Its extra blit, hashing and initial property inspection are diagnostic costs. Continuous statistics retain all frames' metadata, not all frames' pixel allocations. The single output buffer belongs to this synchronous consumer; it is reusable only after that consumer completes. This is not a promise that retaining a producer-owned IOSurface prevents overwrite, nor a general asynchronous frame queue.

The consumer's Metal library is compiled only in Actions, hash-verified on the host, loaded from the temporary device directory, and removed with the executable. GPU execution is completed before returning from the callback. Further fence evidence is required before claiming that a delayed downstream GPU or hardware encoder can retain the producer buffer safely.

`--inspect-encoder` creates and prepares temporary hardware-required H.264/HEVC sessions solely to inspect native BGRA source-pool negotiation and hardware status, then invalidates them. It submits no frames and produces no encoded output. Accepted source attributes do not prove that the encoder avoids internal color conversion or copies, or that it acquires a source read fence before the compositor can recycle that source.

Writeback results also export the delivered color attachments to host-only `color-metadata.json`. Missing attachments remain absent; unsupported serialization types fail explicitly instead of silently inventing a color space.

`--encode-test` submits native IOSurface-backed frames directly to a hardware-required VideoToolbox session. `--copy-input` explicitly measures an owned IOSurface input produced with one Metal texture blit and requires one inflight frame. There is no automatic capture-path substitution. Direct input supports a bounded one- or two-frame encode/export limit (`--inflight`), skips arrivals when that limit is occupied, disables frame reordering, and preserves access-unit order even if output callbacks arrive out of order. It applies the actual source color tags to the encoder before its first submission. `--low-latency` explicitly measures the native rate-control mode; it is not assumed to improve throughput or quality. An encoder retaining a buffer alone does not establish producer synchronization; direct-input correctness remains subject to hardware validation.

The NV12 encoder experiment requests native-resolution video-range NV12 directly from the same native writeback producer, then submits that IOSurface to VideoToolbox. It tests whether capture can produce the encoder's required chroma layout without a separate RGB intermediate and subsequent conversion. It does not replace the verified full-fidelity BGRA snapshot component. Composition, color fidelity, synchronization and hidden processing costs require independent hardware comparison before selecting a streaming default.

The low-latency encoder can reject the optional hardware-status query even after hardware-required session creation succeeds. The experiment reports that exact status and a null reported value; it does not substitute a software encoder or claim that an unsupported query returned true.

Use `-` in place of the input filename for an event-driven live input pipe. An explicit `--consumer-acks` argument writes one little-endian 64-bit sequence number to standard output after each decoded surface has been consumed. Connect this acknowledgement pipe to the native probe's standard input and select its matching `--consumer-acks` option. The encoder then bounds all submitted-but-not-consumed frames to `--inflight`, rather than releasing a credit when bytes merely enter a transport buffer. It skips new captures before encoding when credits are exhausted, preserving encoded reference dependencies. Malformed, duplicate or out-of-order acknowledgements fail the experiment; end-of-stream inside a frame is an error. Native acknowledgement timestamps measure capture-arrival-to-consumer-return on a single clock, including the return link; they do not measure physical display latency. These are bounded diagnostic runs, not an unlimited application server.

Actions also builds `mios-capture`, the runtime component, separately from the investigation probe. Its capture path excludes Metal-copy experiments, tracing, raw-frame exports and finite per-frame diagnostic history. `--version` identifies the built commit; `--capabilities` queries the native display and prepares hardware-required native/scaled H.264/HEVC modes for negotiation; `--serve` selects direct NV12 encoding with two consumer credits. UIKit is loaded only in the separate capability-query process. Encoder preparation is capability evidence, not a claim that a complete streaming session has been tested. The Windows application must intersect these modes with its own decoder capabilities before exposing controls.

The control stream can update bitrate without restarting capture: send `MIOS_CONSUMER_BITRATE` followed by the requested bitrate, both little-endian 64-bit values. Property updates serialize with encode submission and report their actual API outcome on the diagnostic channel. Incomplete commands and rejected property updates fail explicitly.

The runtime accepts `MIOS_CONSUMER_MODE` followed by `MIOSWireMode` for codec, output size or frame-rate changes. It stops the old producer, completes encoding and waits for consumption acknowledgements before replacing the session inside the same process. Frame sequence numbers continue across this boundary. A bitrate-only change uses the existing session. `MIOS_MODE` reports the newly prepared session and its first sequence number; receipt of actual frames remains the acceptance condition.

`MIOS_CONSUMER_CLOCK` followed by a client monotonic timestamp returns native receive/send timestamps on the diagnostic channel. This also maintains connection liveness during an unchanged screen. The runtime has a 15-second control-inactivity deadline; the client must send clock requests during idle periods. This deadline detects a lost consumer and cancels blocked output. It does not pace, poll or generate display frames. Clock-offset estimates must retain round-trip uncertainty and must not be labeled physical screen latency.

`--trace-status` inspects the installed tracing facility. `--trace-fences` records three seconds of IOSurface fence events using the installed native trace utility and exports raw and decoded records to the host. A foreground tracing session prevents this experiment from starting. The temporary tracing executable alone receives the persona-management entitlement during local signing; capture does not require it. Temporary device trace files are removed with the probe.

Technical references and source-use notes are in [docs/references.md](docs/references.md). Scope and implementation rules are in [AGENTS.md](AGENTS.md).
