# mios 0.5.12

- Keep capture diagnostics out of the encoder lock and reduce Core Media buffer lookups.
- Coalesce Windows redraw requests, reuse compressed storage across moderate frame growth, and query audio device periods on demand.
- Simplify input cleanup and write RTP video prefixes directly into reassembly storage.

Update the Windows executable and RootHide package together. Existing pairing records are retained.
