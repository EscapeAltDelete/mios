# mios 0.5.6

- Cache verified iOS hardware encoder modes and initialize the Windows GPU while the iPad reports its capabilities. The selected encoder is validated afresh on each connection.
- Replace the JSON capability response with a bounded binary table. The response was 86% smaller on the tested iPad.

Update the Windows executable and RootHide package together. Existing pairing records are retained.
