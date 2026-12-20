# mios 0.5.16

- Fix PyroWave failing on the first frame when iOS supplies a capture buffer whose dimensions differ from the selected resolution. Matching buffers still go directly to Metal.
- Choose **Settings → Video → Codec → PyroWave** after connecting. Lower the resolution if the GPU or connection cannot sustain the selected frame rate.

Update both components together. Existing pairings are retained.
