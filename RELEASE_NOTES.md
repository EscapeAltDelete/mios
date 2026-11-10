# mios 0.5.2

Unreleased: right-click in the mirrored video holds the native iOS Home button; releasing the mouse releases Home. Focus loss, capture cancellation and disconnect release the button. Mouse-wheel and left-touch behavior are preserved.

Home uses a separate native HID consumer control on the existing authenticated input connection, independent of keyboard injection and video acknowledgements. It is available only when the device advertises the capability. Matching input-protocol4 Windows and iOS components are required. On-device Home behavior remains pending hardware verification; no older release assets are modified.
