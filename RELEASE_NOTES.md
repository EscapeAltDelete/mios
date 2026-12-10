# mios 0.5.3

- The iOS Wi-Fi sender uses the bundled OpenSSL backend for SRTP and scans encoded video more efficiently. These changes reduce sender work while preserving the encrypted media format and encoded video.
- Windows omits redundant per-frame Wi-Fi acknowledgments. The iOS sender still returns capture credits locally, and USB retains its Windows acknowledgments.

Install the matching Windows executable and RootHide package.
