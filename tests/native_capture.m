#import "../native/capture.m"
#include <assert.h>

int main(void) {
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
    }
}
