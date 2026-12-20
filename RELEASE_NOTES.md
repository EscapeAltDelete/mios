# mios 0.5.15

- Choose **Settings → Video → Codec → PyroWave** after connecting, then click **Apply**. H.264 and HEVC remain available. PyroWave requires Metal encoding and a compatible Direct3D 12 GPU with Direct3D 11 texture sharing.
- PyroWave encodes each frame independently over USB or Wi-Fi. It needs substantially more bandwidth. Start with the lower bitrate and reduce resolution if frames drop.
- H.264 and HEVC now space periodic keyframes five seconds apart at the selected frame rate. Wi-Fi capture can resume as soon as the relay owns a complete frame.

Update both components together. Existing pairings are retained. PyroWave can run below the selected frame rate when GPU time or link bandwidth is limited.
