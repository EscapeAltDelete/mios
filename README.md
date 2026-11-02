# mios

Native IOSurface capture investigation. The current executable is a research probe, not a claim of a production-safe compositor capture component. Its lifetime test distinguishes a retained allocation from an immutable completed frame.

The probe opens the target display's IOKit service and requests the displayed layer's IOSurface Mach right. It imports that existing surface into Metal and performs a lossless BGRA readback for host export. Acquisition, producer reuse, GPU completion and host export are separate concerns. No compositor render is requested by this path.

Builds run in GitHub Actions using the pinned workflow and Xcode toolchain. Device inspection and tests run directly from the local host. All development files and results reside under `~/Downloads/mios`; device connection details and SSH keys reside in its protected `credentials` directory. GitHub operations use EscapeAltDelete, and commits use `escapealtdelete` with its GitHub noreply address.

From the checkout at `~/Downloads/mios/repo`, run:

```powershell
python scripts/github_build.py
python scripts/run_probe.py <build_id>
python scripts/run_probe.py <build_id> --verify-lease
python scripts/run_probe.py <build_id> --inspect-api
```

The build command downloads the CI executable and provenance to the host, then deletes the GitHub run, logs and artifacts. The device command verifies the executable's hash, signs it using the installed RootHide tools, executes it over authenticated SSH, streams its pixels and diagnostics to the host, and removes its temporary device files. The host requires Python, Paramiko, a stored EscapeAltDelete Git credential, and the already-enrolled dedicated SSH identity. `credentials/device.json` supplies `host` and `username`; credentials and device information belong exclusively on the host.

Each result directory contains native layout metadata, BGRA bytes, a SHA-256 digest, tested entitlements, CI provenance, process diagnostics and cleanup status. The BGRA layout follows the original surface orientation. Presentation rotation is a separate pixel permutation; it must not be mistaken for a different native storage layout or silently applied to the captured data.

`--verify-lease` reads pixels before and after display-buffer turnover while retaining the original surface right. It fails on changed held pixels or inconclusive turnover. Use an ordinary app transition during that test. A returned surface ID or a successful still-frame export alone is insufficient evidence of safe producer reuse or complete multi-plane display output.

`--inspect-api` exports bounded code bytes from the process's loaded graphics entry points, display power state and displayed-layer metadata through the native framebuffer API. It does not invoke unverified accelerator operations. Inspection output remains on the host alongside the device diagnostics. Capture accepts `--layer 0`, `1`, `2` or `3` for explicit investigation of a display plane; it defaults to layer 0. It does not automatically select or combine planes, or establish that a particular plane contains the complete display.

Technical references and source-use notes are in [docs/references.md](docs/references.md). Scope and implementation rules are in [AGENTS.md](AGENTS.md).
