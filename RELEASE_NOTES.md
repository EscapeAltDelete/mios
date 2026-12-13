# mios 0.5.10

- Remove redundant Windows renderer state and status-message copies, and reuse the existing application directory reference.
- Simplify native hardware encoder specifications and avoid scheduling output jobs for failed or cancelled frames. Existing encoder settings and keyframe cadence are unchanged.

Update the Windows executable and RootHide package together. Existing pairing records are retained.
