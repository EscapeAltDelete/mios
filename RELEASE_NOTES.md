# mios 0.5.0

Native capture discovers the active display dimensions and maximum refresh capability instead of checking a single iPad resolution. Encoder configuration probes use the actual source geometry. Coded and visible dimensions are distinct so odd native edges can be padded through VideoToolbox clean-aperture processing and cropped during GPU presentation. Windows probes reported hardware modes, uses the actual aspect ratio and nominal frame rate, and negotiates an available mode when a saved configuration belongs to another display. Touch mapping uses the visible image without encoded padding.

CI validates the protocol, geometry and touch-edge contracts and builds the matching portable EXE and RootHide package. Actual encoder padding, iPhone streaming, rotation and input acceptance must be demonstrated after installing the updated package. No performance improvement, protected-content bypass or universal future-iOS compatibility is claimed. Native private-interface availability, jailbreak support and hardware codec capabilities remain actual requirements. Published releases remain unchanged.

## Installation and verification limits

Install this release's `mios-roothide.deb` through Sileo in a compatible RootHide environment, then launch the matching portable `mios.exe`. Update both components together; older capture protocols are not compatible. Existing pairing records are preserved. Official Apple USB software remains a separate USB prerequisite; Wi-Fi uses authenticated DTLS-SRTP.

GitHub Actions builds both artifacts and runs the automated contracts. Windows startup and shutdown passed on the development machine before this version-label rebuild. Device attempts currently close before media negotiation, including with the older published Windows baseline. No successful matching-runtime iPhone/iPad streaming or touch acceptance is claimed for this preview. The updated package has not been installed on the test devices; new native geometry and padding still require hardware verification.
