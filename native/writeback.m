#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#import <mach/mach_time.h>

extern int writeAll(const void *, size_t);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern CFDictionaryRef IOSurfaceCopyAllValues(IOSurfaceRef);
extern id<MTLCommandBuffer> readPixels(id<MTLCommandQueue>, id<MTLTexture>, id<MTLBuffer>, id<MTLBuffer>, size_t, size_t);

// Signatures inspected on the target. No encoder or movie writer is created.
@interface FigScreenCaptureConfiguration : NSObject
@property(nonatomic) CGSize size;
@property(nonatomic) uint32_t pixelFormat;
@property(nonatomic) int64_t imagePoolSize;
@property(nonatomic) BOOL includePrivateContent;
@property(nonatomic, copy) NSString *clientName;
- (CFDictionaryRef)getFVDOptions;
@end

@interface FigScreenCaptureController : NSObject
+ (instancetype)screenCaptureControllerWithCaptureConfiguration:(FigScreenCaptureConfiguration *)configuration;
@property(nonatomic, weak) id delegate;
- (void)startCapture;
- (void)stopCapture;
@end

@interface MIOSFrameReceiver : NSObject {
@public
    NSCondition *condition;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLBuffer> pixels;
    size_t width, height, rowBytes;
    uint32_t surfaceID, lastID;
    uint64_t transformFlags, arrivalTicks, copyTicks, gpuNanoseconds;
    int32_t error;
    bool finished, verify;
    unsigned turnovers, frames;
    CMTime presentationTime, lastTime;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
}
@end

@implementation MIOSFrameReceiver
- (instancetype)init {
    self = [super init];
    if (self) {
        condition = [NSCondition new];
        if (!condition) return nil;
    }
    return self;
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)frame transformFlags:(uint64_t)flags {
    (void)controller;
    @autoreleasepool {
        [condition lock];
        if (!finished || verify) {
            CVPixelBufferRef image = frame ? CMSampleBufferGetImageBuffer(frame) : NULL;
            IOSurfaceRef surface = image ? CVPixelBufferGetIOSurface(image) : NULL;
            if (!surface || !CMSampleBufferDataIsReady(frame)) {
                error = kCMSampleBufferError_DataFailed;
                fprintf(stderr, "Writeback sample is not a ready IOSurface\n");
            } else if (finished) {
                CMTime timestamp = CMSampleBufferGetPresentationTimeStamp(frame);
                if (CMTIME_IS_NUMERIC(timestamp) && CMTimeCompare(timestamp, lastTime) > 0) {
                    ++frames;
                    lastTime = timestamp;
                }
                uint32_t current = IOSurfaceGetID(surface);
                if (current != lastID) ++turnovers;
                lastID = current;
            } else {
                arrivalTicks = mach_absolute_time();
                if (verify) {
                    CFDictionaryRef properties = IOSurfaceCopyAllValues(surface);
                    CFDictionaryRef attachments = CVBufferCopyAttachments(image, kCVAttachmentMode_ShouldPropagate);
                    fprintf(stderr, "Writeback surface properties: %s\nWriteback color attachments: %s\n",
                        properties ? [(__bridge NSDictionary *)properties description].UTF8String : "none",
                        attachments ? [(__bridge NSDictionary *)attachments description].UTF8String : "none");
                    if (properties) CFRelease(properties);
                    if (attachments) CFRelease(attachments);
                }
                width = CVPixelBufferGetWidth(image);
                height = CVPixelBufferGetHeight(image);
                rowBytes = width * 4;
                uint32_t format = CVPixelBufferGetPixelFormatType(image);
                size_t length = rowBytes * height;
                if (width != 1620 || height != 2160 || format != kCVPixelFormatType_32BGRA ||
                    IOSurfaceGetPixelFormat(surface) != kCVPixelFormatType_32BGRA || CVPixelBufferIsPlanar(image) ||
                    CVPixelBufferGetBytesPerRow(image) < rowBytes || length > 64 * 1024 * 1024 || CVPixelBufferGetDataSize(image) < length ||
                    !CMTIME_IS_NUMERIC(CMSampleBufferGetPresentationTimeStamp(frame))) {
                    error = kCMSampleBufferError_InvalidMediaFormat;
                    fprintf(stderr, "Invalid writeback layout or presentation timestamp: %zux%zu format=0x%08x row=%zu\n", width, height, format, rowBytes);
                } else {
                    MTLTextureDescriptor *descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                        MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
                    descriptor.storageMode = MTLStorageModeShared;
                    descriptor.usage = MTLTextureUsageShaderRead;
                    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
                    pixels = [device newBufferWithLength:length options:MTLResourceStorageModeShared];
                    id<MTLBuffer> comparison = verify ? [device newBufferWithLength:length options:MTLResourceStorageModeShared] : nil;
                    if (!texture || !pixels || (verify && !comparison)) {
                        error = kCMSampleBufferError_AllocationFailed;
                    } else {
                        uint64_t begin = mach_absolute_time();
                        id<MTLCommandBuffer> command = readPixels(queue, texture, pixels, comparison, width, height);
                        if (!command) error = kCMSampleBufferError_DataFailed;
                        copyTicks = mach_absolute_time() - begin;
                        if (command) gpuNanoseconds = (uint64_t)((command.GPUEndTime - command.GPUStartTime) * 1e9);
                        surfaceID = lastID = IOSurfaceGetID(surface);
                        transformFlags = flags;
                        presentationTime = lastTime = CMSampleBufferGetPresentationTimeStamp(frame);
                        if (verify && !error) {
                            bool equal = memcmp(pixels.contents, comparison.contents, length) == 0;
                            fprintf(stderr, "Writeback GPU reads_match=%d\n", equal);
                            if (!equal) error = kCMSampleBufferError_DataFailed;
                            CC_SHA256(pixels.contents, (CC_LONG)length, digest);
                        }
                    }
                }
            }
            finished = true;
            [condition signal];
        }
        [condition unlock];
    }
}
- (void)screenCaptureController:(id)controller didFailWithStatus:(int32_t)status {
    (void)controller;
    [condition lock];
    error = status ? status : kCMSampleBufferError_DataFailed;
    finished = true;
    [condition signal];
    [condition unlock];
}
- (void)screenCaptureControllerDidReceiveClearScreen:(id)controller {
    [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled];
}
- (void)screenCaptureControllerMediaServicesWereReset:(id)controller {
    [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataFailed];
}
- (void)screenCaptureControllerWasPreempted:(id)controller {
    [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled];
}
@end

int captureWriteback(bool verifyCopy) {
    uint64_t begin = mach_absolute_time();
    Class configurationClass = NSClassFromString(@"FigScreenCaptureConfiguration");
    Class controllerClass = NSClassFromString(@"FigScreenCaptureController");
    if (!configurationClass || !controllerClass) {
        fprintf(stderr, "Native writeback classes unavailable\n"); return 1;
    }
    FigScreenCaptureConfiguration *configuration = [configurationClass new];
    configuration.size = (CGSize){1620, 2160};
    configuration.pixelFormat = kCVPixelFormatType_32BGRA;
    configuration.imagePoolSize = 2;
    configuration.includePrivateContent = YES;
    configuration.clientName = @"mios";
    MIOSFrameReceiver *receiver = [MIOSFrameReceiver new];
    FigScreenCaptureController *controller = [controllerClass screenCaptureControllerWithCaptureConfiguration:configuration];
    if (!configuration || !receiver || !controller) {
        fprintf(stderr, "Native writeback allocation failed\n"); return 1;
    }
    receiver->verify = verifyCopy;
    if (verifyCopy) fprintf(stderr, "Writeback request: %s\n", [(__bridge NSDictionary *)[configuration getFVDOptions] description].UTF8String);
    receiver->device = MTLCreateSystemDefaultDevice();
    receiver->queue = [receiver->device newCommandQueue];
    if (!receiver->device || !receiver->queue) {
        fprintf(stderr, "Native writeback Metal initialization failed\n"); return 1;
    }
    controller.delegate = receiver;
    uint64_t started = mach_absolute_time();
    [controller startCapture];
    [receiver->condition lock];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!receiver->finished && [receiver->condition waitUntilDate:deadline]) {}
    if (!receiver->finished) {
        fprintf(stderr, "Timed out waiting for a native writeback frame\n");
        receiver->error = kCMSampleBufferError_DataFailed;
    }
    receiver->finished = true;
    uint64_t acquired = mach_absolute_time();
    if (verifyCopy && receiver->pixels && !receiver->error) {
        while (receiver->frames < 3 && !receiver->error && [receiver->condition waitUntilDate:deadline]) {}
        if (receiver->frames < 3) {
            fprintf(stderr, "Writeback frame production test inconclusive: frames=%u turnovers=%u last_surface=%u\n",
                receiver->frames, receiver->turnovers, receiver->lastID);
            receiver->error = kCMSampleBufferError_DataFailed;
        }
    }
    int32_t error = receiver->error;
    [receiver->condition unlock];
    controller.delegate = nil;
    [controller stopCapture];
    if (error || !receiver->pixels) {
        fprintf(stderr, "Native writeback failed or timed out: %d\n", error); return 1;
    }
    if (verifyCopy) {
        unsigned char after[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(receiver->pixels.contents, (CC_LONG)(receiver->rowBytes * receiver->height), after);
        bool unchanged = memcmp(receiver->digest, after, sizeof after) == 0;
        fprintf(stderr, "Writeback snapshot later_frames=%u turnovers=%u pixels_unchanged=%d\n", receiver->frames, receiver->turnovers, unchanged);
        if (!unchanged) return 1;
    }
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    size_t length = receiver->rowBytes * receiver->height;
    char header[1024];
    int count = snprintf(header, sizeof header,
        "{\"schema\":2,\"source\":\"native_writeback\",\"width\":%zu,\"height\":%zu,"
        "\"source_pixel_format\":%u,\"surface_id\":%u,\"transform_flags\":%llu,"
        "\"bgra_bytes\":%zu,\"bgra_bytes_per_row\":%zu,\"acquire_ns\":%llu,\"copy_ns\":%llu,"
        "\"setup_ns\":%llu,\"frame_ready_ns\":%llu,\"gpu_execution_ns\":%llu,"
        "\"presentation_time_value\":%lld,\"presentation_time_scale\":%d,\"presentation_time_flags\":%u,\"presentation_time_epoch\":%lld}\n",
        receiver->width, receiver->height, kCVPixelFormatType_32BGRA, receiver->surfaceID,
        (unsigned long long)receiver->transformFlags, length, receiver->rowBytes,
        (unsigned long long)((acquired - begin) * timebase.numer / timebase.denom),
        (unsigned long long)(receiver->copyTicks * timebase.numer / timebase.denom),
        (unsigned long long)((started - begin) * timebase.numer / timebase.denom),
        (unsigned long long)((receiver->arrivalTicks - started) * timebase.numer / timebase.denom),
        (unsigned long long)receiver->gpuNanoseconds,
        (long long)receiver->presentationTime.value, receiver->presentationTime.timescale,
        receiver->presentationTime.flags, (long long)receiver->presentationTime.epoch);
    if (count < 0 || (size_t)count >= sizeof header) {
        fprintf(stderr, "Writeback header serialization failed\n"); return 1;
    }
    int exportError = writeAll(header, (size_t)count);
    if (!exportError) exportError = writeAll(receiver->pixels.contents, length);
    if (exportError) { fprintf(stderr, "Writeback export: %s\n", strerror(exportError)); return 1; }
    return 0;
}
