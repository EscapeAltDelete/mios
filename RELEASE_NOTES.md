# mios 0.5.14

- Wi-Fi video can use a repair packet that arrives before the last surviving fragment of the current frame.
- Capture continues after an isolated encoder frame drop and requests a keyframe.
- Interrupted pairing revocations can be retried. Revoking one computer leaves other paired computers connected.
- Fix missed Windows socket notifications and TLS retries when the connection is busy.

Update the Windows executable and RootHide package together. Existing pairing records are retained.
