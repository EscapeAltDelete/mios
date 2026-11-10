# mios 0.5.1

Development preview hotfix for capture startup on devices whose render buffers differ from physical panel dimensions. Native capture now validates the actual IOSurface-backed sample instead of rejecting it solely for that size difference. Source buffer attributes no longer impose physical-panel dimensions on compositor-owned buffers. The selected output resolution and hardware encoder remain unchanged.

Windows preserves a specific native source error instead of overwriting it with the final encoder summary. Rejected-source errors include actual dimensions, pixel format, readiness and timestamp details.

Update both `mios.exe` and `mios-roothide.deb`; install the package through Sileo. Existing pairing records are preserved. Both files are built together in GitHub Actions. Full updated-package iPhone streaming acceptance remains pending; this preview does not claim verified future-device compatibility or performance improvements. Keyboard forwarding and precise audio/video synchronization remain unfinished.
