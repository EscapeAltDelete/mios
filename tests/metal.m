#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import "../native/pyrowave.h"
#include <assert.h>

// Keep the real command buffers until the synchronous encoder returns. Reading
// their timestamps afterwards adds no waits or commands to the measured work.
@interface MeasuredQueue : NSObject {
@public
    id<MTLCommandQueue> queue;
    NSMutableArray<id<MTLCommandBuffer>> *buffers;
}
@end
@implementation MeasuredQueue
- (id)forwardingTargetForSelector:(SEL)selector { (void)selector; return queue; }
- (id<MTLCommandBuffer>)record:(id<MTLCommandBuffer>)buffer {
    [buffers addObject:buffer];
    return buffer;
}
- (id<MTLCommandBuffer>)commandBuffer { return [self record:queue.commandBuffer]; }
- (id<MTLCommandBuffer>)commandBufferWithUnretainedReferences { return [self record:queue.commandBufferWithUnretainedReferences]; }
- (id<MTLCommandBuffer>)commandBufferWithDescriptor:(MTLCommandBufferDescriptor *)desc {
    return [self record:[queue commandBufferWithDescriptor:desc]];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 3);
        unsigned width = (unsigned)atoi(argv[1]), height = (unsigned)atoi(argv[2]);
        assert(width >= 64 && height >= 64 && width <= 8192 && height <= 8192 && !((width | height) & 1));
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        MeasuredQueue *measured = [MeasuredQueue new];
        measured->queue = [device newCommandQueue];
        measured->buffers = [NSMutableArray array];
        EmberwaveContext *context = NULL;
        assert(!emberwave_context_create_metal((__bridge void *)device, (__bridge void *)measured, &context));
        EmberwaveEncoder *encoder = pyroEncoder(context, width, height);
        CVMetalTextureCacheRef cache = pyroCache(context);
        assert(encoder && cache);
        CVPixelBufferRef image = NULL;
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{},
            (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        assert(!CVPixelBufferCreate(NULL, width, height, MIOS_SOURCE_FORMAT, (__bridge CFDictionaryRef)attributes, &image));
        assert(!CVPixelBufferLockBaseAddress(image, 0));
        for (unsigned y = 0; y < height; ++y) {
            uint8_t *row = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(image, 0) + y * CVPixelBufferGetBytesPerRowOfPlane(image, 0);
            for (unsigned x = 0; x < width; ++x) row[x] = 16 + ((x + y) % 220);
        }
        memset(CVPixelBufferGetBaseAddressOfPlane(image, 1), 128, CVPixelBufferGetBytesPerRowOfPlane(image, 1) * (height / 2));
        assert(!CVPixelBufferUnlockBaseAddress(image, 0));
        size_t budget = width * height / 8;
        NSMutableData *data = [NSMutableData dataWithLength:budget];
        for (unsigned frame = 0; frame < 100; ++frame) { @autoreleasepool {
            [measured->buffers removeAllObjects];
            MIOSWireFrame wire = {.width=width, .height=height};
            double start = CACurrentMediaTime();
            assert(!pyroEncode(encoder, cache, image, data.mutableBytes, budget, &wire));
            double end = CACurrentMediaTime(), first = end, last = start, active = 0;
            assert(measured->buffers.count && wire.keyframe && wire.bytes && wire.bytes <= budget);
            for (id<MTLCommandBuffer> buffer in measured->buffers) {
                assert(buffer.status == MTLCommandBufferStatusCompleted);
                double begin = buffer.GPUStartTime, finish = buffer.GPUEndTime;
                assert(begin > 0 && finish >= begin);
                first = MIN(first, begin);
                active += MAX(0., finish - MAX(begin, last));
                last = MAX(last, finish);
            }
            printf("%u %.4f %.4f %.4f %.4f %lu\n", frame, (end-start)*1000, (first-start)*1000,
                active*1000, (end-last)*1000, (unsigned long)measured->buffers.count);
        } }
        CVPixelBufferRelease(image);
        CFRelease(cache);
        emberwave_encoder_destroy(encoder);
        emberwave_context_destroy(context);
    }
}
