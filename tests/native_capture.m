#import "../native/capture.m"
#include <assert.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        MIOSVideoEncoder *encoder = [MIOSVideoEncoder new];
        encoder->sequenceBase = 41;
        encoder->submitted = encoder->inFlight = 2;
        // A later drop cannot free the slot of the earlier outstanding frame.
        [encoder output:NULL status:noErr flags:kVTEncodeInfo_FrameDropped submission:2];
        dispatch_sync(encoder->outputQueue, ^{});
        assert(!encoder->error && encoder->forceKeyframe && encoder->inFlight == 2);
        assert(encoder->encoderDropped == 0);
        [encoder output:NULL status:noErr flags:kVTEncodeInfo_FrameDropped submission:1];
        dispatch_sync(encoder->outputQueue, ^{});
        assert(!encoder->error && !encoder->inFlight && encoder->encoderDropped == 2);
        assert(!encoder->completed && !encoder->acknowledged);

        // Reuse both slots, with the first surviving sample awaiting its ACK.
        memset(encoder->frames, 0, sizeof encoder->frames);
        encoder->submitted = 4;
        encoder->inFlight = 2;
        encoder->completed = 1;
        encoder->forceKeyframe = false;
        [encoder output:NULL status:noErr flags:kVTEncodeInfo_FrameDropped submission:2];
        assert(!encoder->forceKeyframe && !encoder->frames[1].finished);
        [encoder output:NULL status:noErr flags:kVTEncodeInfo_FrameDropped submission:4];
        dispatch_sync(encoder->outputQueue, ^{});
        assert(encoder->inFlight == 1 && encoder->encoderDropped == 3);
        [encoder acknowledge:41];
        assert(!encoder->error && !encoder->inFlight && encoder->acknowledged == 1);
        [encoder acknowledge:42];
        assert(encoder->error == EPROTO);

        MIOSVideoEncoder *failed = [MIOSVideoEncoder new];
        failed->submitted = failed->inFlight = 1;
        [failed output:NULL status:kVTInvalidSessionErr flags:kVTEncodeInfo_FrameDropped submission:1];
        assert(failed->error == kVTInvalidSessionErr && !failed->encoderDropped);

        MIOSCaptureSettings settings = {.codec=MIOS_CODEC_H264, .height=720, .fps=60, .bitrate=20000000};
        MIOSNativeDisplay display = {1280, 720, 60};
        MIOSVideoEncoder *switcher = [MIOSVideoEncoder new];
        switcher->settings = &settings;
        switcher->display = &display;
        switcher->codec = settings.codec;
        [switcher applyMode:(MIOSWireMode){MIOS_CODEC_PYROWAVE, 720, 60, 56000000}];
        assert(settings.reconfigure && switcher->stopping && settings.codec == MIOS_CODEC_PYROWAVE);
        assert(pyroBudget(settings.bitrate, settings.fps) == 116666 && !pyroBudget(UINT32_MAX, 1));
        [switcher applyMode:(MIOSWireMode){MIOS_CODEC_HEVC, 720, 60, 40000000}];
        assert(settings.codec == MIOS_CODEC_HEVC && settings.bitrate == 40000000);
        assert(argc == 2);
        FILE *fixture = fopen(argv[1], "wb");
        assert(fixture);
        EmberwaveContext *gpu = pyroContext();
        assert(gpu);
        CVMetalTextureCacheRef cache = pyroCache(gpu);
        enum { width = 644, height = 384 };
        EmberwaveEncoder *wave = pyroEncoder(gpu, width, height);
        assert(cache && wave);
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{},
            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        CVPixelBufferRef image = NULL;
        assert(!CVPixelBufferCreate(NULL, width, height, MIOS_SOURCE_FORMAT, (__bridge CFDictionaryRef)attributes, &image));
        uint8_t bytes[width * height / 8];
        MIOSPyroScale scale = {0};
        for (unsigned seq = 0; seq < 2; ++seq) {
            assert(!CVPixelBufferLockBaseAddress(image, 0));
            for (unsigned y = 0; y < height; ++y) {
                uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) + y * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
                for (unsigned x = 0; x < width; ++x) row[x] = 24 + seq * 100 + x * 96 / width + (y % 8);
            }
            memset(CVPixelBufferGetBaseAddressOfPlane(image, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(image, 1) * (height / 2));
            assert(!CVPixelBufferUnlockBaseAddress(image, 0));
            CVPixelBufferRef source = image;
            assert(!pyroSource(&scale, &source, width, height) && source == image);
            assert(!pyroSource(&scale, &source, width / 2, height / 2));
            assert(source == scale.output && CVPixelBufferGetWidth(source) == width / 2 &&
                CVPixelBufferGetHeight(source) == height / 2 && CVPixelBufferGetIOSurface(source));
            MIOSWireFrame wire = {.magic=MIOS_FRAME_MAGIC, .sequence=seq, .codec=MIOS_CODEC_PYROWAVE,
                .width=width, .height=height, .visible_width=width, .visible_height=height, .nominal_fps=60,
                .color_primaries=1, .transfer_function=13, .ycbcr_matrix=1};
            assert(!pyroEncode(wave, cache, image, bytes, sizeof bytes, &wire));
            assert(wire.keyframe && wire.bytes && wire.bytes <= sizeof bytes);
            assert(fwrite(&wire, sizeof wire, 1, fixture) == 1 && fwrite(bytes, wire.bytes, 1, fixture) == 1);
        }
        assert(!fclose(fixture));
        pyroScaleRelease(&scale);
        CVPixelBufferRelease(image);
        CFRelease(cache);
        emberwave_encoder_destroy(wave);
        emberwave_context_destroy(gpu);
        puts("Metal NV12 PyroWave encode passed");
    }
}
