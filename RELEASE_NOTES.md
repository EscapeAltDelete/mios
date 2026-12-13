# mios 0.5.9

- Reuse verified iPad encoder capabilities across unrelated updates. Each connection still validates the selected hardware encoder afresh.
- Share encoder setup between capability discovery and live capture, and share frame layout validation across Windows decoding paths.
- Query WASAPI stream latency only when the audio acceptance test needs it.

Update the Windows executable and RootHide package together. Existing pairing records are retained.
