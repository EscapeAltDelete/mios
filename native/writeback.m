#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#import <mach/mach_time.h>
#import <mach/mach.h>
#import <sys/resource.h>

extern int writeAll(const void *, size_t);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern CFDictionaryRef IOSurfaceCopyAllValues(IOSurfaceRef);
extern bool readPixels(id<MTLCommandQueue>, id<MTLTexture>, id<MTLBuffer>, id<MTLBuffer>, size_t, size_t, uint64_t *);
extern bool consumeSurface(id<MTLCommandQueue>, id<MTLTexture>, id<MTLComputePipelineState>, id<MTLBuffer>, id<MTLBuffer>, id<MTLSharedEvent>, unsigned, uint64_t *);

// Signatures inspected on the target. No encoder or movie writer is created.
@interface FigScreenCaptureConfiguration : NSObject
@property(nonatomic) CGSize size;
@property(nonatomic) uint32_t pixelFormat;
@property(nonatomic) int64_t imagePoolSize;
@property(nonatomic) BOOL includePrivateContent;
@property(nonatomic) CMTime minFrameInterval;
@property(nonatomic, copy) NSString *clientName;
- (CFDictionaryRef)getFVDOptions;
@end

@interface FigScreenCaptureController : NSObject
+ (instancetype)screenCaptureControllerWithCaptureConfiguration:(FigScreenCaptureConfiguration *)configuration;
@property(nonatomic, weak) id delegate;
- (void)startCapture;
- (void)stopCapture;
@end

typedef struct {
    uint64_t arrival, copy, gpu, callback, footprint;
    CMTime timestamp;
    uint32_t surface;
    uint64_t flags;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
} MIOSFrameTiming;

@interface MIOSFrameReceiver : NSObject {
@public
    NSCondition *condition;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLBuffer> pixels;
    id<MTLBuffer> comparison;
    MTLTextureDescriptor *descriptor;
    id<MTLComputePipelineState> consumer;
    id<MTLBuffer> rowHashes;
    id<MTLSharedEvent> event;
    unsigned delayMilliseconds;
    NSDictionary *colorAttachments;
    size_t width, height, rowBytes;
    uint32_t surfaceID, lastID;
    uint64_t transformFlags, arrivalTicks, copyTicks, gpuNanoseconds;
    int32_t error;
    bool finished, verify;
    unsigned turnovers, frames;
    unsigned targetFrames, captured;
    MIOSFrameTiming *timings;
    CMTime presentationTime, lastTime;
    unsigned char digest[CC_SHA256_DIGEST_LENGTH];
}
@end

@implementation MIOSFrameReceiver
- (void)dealloc { free(timings); }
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
    uint64_t callbackBegin = mach_absolute_time();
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
                if (captured == 0 || captured + 1 == targetFrames)
                    colorAttachments = CFBridgingRelease(CVBufferCopyAttachments(image, kCVAttachmentMode_ShouldPropagate));
                if (verify && captured == 0) {
                    CFDictionaryRef properties = IOSurfaceCopyAllValues(surface);
                    fprintf(stderr, "Writeback surface properties: %s\nWriteback color attachments: %s\n",
                        properties ? [(__bridge NSDictionary *)properties description].UTF8String : "none",
                        colorAttachments ? colorAttachments.description.UTF8String : "none");
                    if (properties) CFRelease(properties);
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
                    id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
                    if (!texture) {
                        error = kCMSampleBufferError_AllocationFailed;
                    } else {
                        uint64_t begin = mach_absolute_time();
                        bool valid = consumer ? consumeSurface(queue, texture, consumer, rowHashes, pixels, event, delayMilliseconds, &gpuNanoseconds) :
                            readPixels(queue, texture, pixels, comparison, width, height, &gpuNanoseconds);
                        if (!valid) error = kCMSampleBufferError_DataFailed;
                        copyTicks = mach_absolute_time() - begin;
                        surfaceID = lastID = IOSurfaceGetID(surface);
                        transformFlags = flags;
                        presentationTime = lastTime = CMSampleBufferGetPresentationTimeStamp(frame);
                        if (consumer && !error) CC_SHA256(rowHashes.contents, (CC_LONG)(height * sizeof(uint32_t)), digest);
                        if (verify && !consumer && !error) {
                            bool equal = memcmp(pixels.contents, comparison.contents, length) == 0;
                            if (!equal || !timings) fprintf(stderr, "Writeback GPU reads_match=%d\n", equal);
                            if (!equal) error = kCMSampleBufferError_DataFailed;
                            CC_SHA256(pixels.contents, (CC_LONG)length, digest);
                        }
                        if (!error) {
                            if (timings) {
                                MIOSFrameTiming *timing = &timings[captured];
                                timing->arrival = arrivalTicks;
                                timing->copy = copyTicks;
                                timing->gpu = gpuNanoseconds;
                                timing->timestamp = presentationTime;
                                timing->surface = surfaceID;
                                timing->flags = flags;
                                if (verify || consumer) memcpy(timing->digest, digest, sizeof digest);
                                if (captured % 60 == 0) {
                                    task_vm_info_data_t memory;
                                    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
                                    kern_return_t status = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &count);
                                    if (status) {
                                        fprintf(stderr, "Capture memory inspection failed: %d\n", status);
                                        error = kCMSampleBufferError_DataFailed;
                                    } else timing->footprint = memory.phys_footprint;
                                }
                                timing->callback = mach_absolute_time() - callbackBegin;
                            }
                            ++captured;
                        }
                    }
                }
            }
            finished = error || !timings || captured == targetFrames;
            if (finished) [condition signal];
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

int captureWriteback(bool verifyCopy, unsigned frameCount, const char *consumerPath, unsigned delayMilliseconds) {
    uint64_t begin = mach_absolute_time();
    struct rusage usageBefore;
    if (getrusage(RUSAGE_SELF, &usageBefore)) { perror("Capture CPU accounting"); return 1; }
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
    if (frameCount > 1) configuration.minFrameInterval = CMTimeMake(1, 60);
    configuration.clientName = @"mios";
    MIOSFrameReceiver *receiver = [MIOSFrameReceiver new];
    FigScreenCaptureController *controller = [controllerClass screenCaptureControllerWithCaptureConfiguration:configuration];
    if (!configuration || !receiver || !controller) {
        fprintf(stderr, "Native writeback allocation failed\n"); return 1;
    }
    receiver->verify = verifyCopy;
    receiver->targetFrames = frameCount;
    receiver->delayMilliseconds = delayMilliseconds;
    if (frameCount > 1) {
        receiver->timings = calloc(frameCount, sizeof(MIOSFrameTiming));
        if (!receiver->timings) { fprintf(stderr, "Capture timing allocation failed\n"); return 1; }
    }
    if (verifyCopy) fprintf(stderr, "Writeback request: %s\n", [(__bridge NSDictionary *)[configuration getFVDOptions] description].UTF8String);
    receiver->device = MTLCreateSystemDefaultDevice();
    receiver->queue = [receiver->device newCommandQueue];
    if (!receiver->device || !receiver->queue) {
        fprintf(stderr, "Native writeback Metal initialization failed\n"); return 1;
    }
    receiver->descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
        MTLPixelFormatBGRA8Unorm width:1620 height:2160 mipmapped:NO];
    receiver->descriptor.storageMode = MTLStorageModeShared;
    receiver->descriptor.usage = MTLTextureUsageShaderRead;
    if (!consumerPath || verifyCopy) receiver->pixels = [receiver->device newBufferWithLength:1620 * 2160 * 4 options:MTLResourceStorageModeShared];
    if (verifyCopy && !consumerPath) receiver->comparison = [receiver->device newBufferWithLength:1620 * 2160 * 4 options:MTLResourceStorageModeShared];
    if (!receiver->descriptor || ((!consumerPath || verifyCopy) && !receiver->pixels) || (verifyCopy && !consumerPath && !receiver->comparison)) {
        fprintf(stderr, "Native writeback pixel allocation failed\n"); return 1;
    }
    if (consumerPath) {
        NSError *libraryError = nil;
        id<MTLLibrary> library = [receiver->device newLibraryWithURL:[NSURL fileURLWithPath:@(consumerPath)] error:&libraryError];
        id<MTLFunction> function = [library newFunctionWithName:@"readSurface"];
        if (function) receiver->consumer = [receiver->device newComputePipelineStateWithFunction:function error:&libraryError];
        receiver->rowHashes = [receiver->device newBufferWithLength:2160 * sizeof(uint32_t) * (verifyCopy ? 2 : 1) options:MTLResourceStorageModeShared];
        if (delayMilliseconds) receiver->event = [receiver->device newSharedEvent];
        if (!receiver->consumer || !receiver->rowHashes || (delayMilliseconds && !receiver->event)) {
            fprintf(stderr, "CI-built GPU consumer initialization failed: %s\n", libraryError.description.UTF8String); return 1;
        }
    }
    controller.delegate = receiver;
    uint64_t started = mach_absolute_time();
    [controller startCapture];
    [receiver->condition lock];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5 + (frameCount > 1 ? frameCount / 10.0 : 0)];
    while (!receiver->finished && [receiver->condition waitUntilDate:deadline]) {}
    if (!receiver->finished) {
        fprintf(stderr, "Timed out waiting for a native writeback frame\n");
        receiver->error = kCMSampleBufferError_DataFailed;
    }
    receiver->finished = true;
    uint64_t acquired = mach_absolute_time();
    if (verifyCopy && frameCount == 1 && receiver->captured && !receiver->error) {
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
    uint64_t stopped = mach_absolute_time();
    struct rusage usageAfter;
    if (getrusage(RUSAGE_SELF, &usageAfter)) { perror("Capture CPU accounting"); return 1; }
    if (error || !receiver->captured) {
        fprintf(stderr, "Native writeback failed or timed out: %d\n", error); return 1;
    }
    NSError *metadataError = nil;
    if (receiver->colorAttachments && ![NSJSONSerialization isValidJSONObject:receiver->colorAttachments]) {
        fprintf(stderr, "Native color attachments contain unsupported export types\n"); return 1;
    }
    NSData *colorData = [NSJSONSerialization dataWithJSONObject:receiver->colorAttachments ?: @{} options:0 error:&metadataError];
    if (!colorData) { fprintf(stderr, "Color metadata serialization failed: %s\n", metadataError.description.UTF8String); return 1; }
    if (verifyCopy && !consumerPath) {
        unsigned char after[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(receiver->pixels.contents, (CC_LONG)(receiver->rowBytes * receiver->height), after);
        bool unchanged = memcmp(receiver->digest, after, sizeof after) == 0;
        fprintf(stderr, "Writeback snapshot captured=%u later_frames=%u turnovers=%u pixels_unchanged=%d\n", receiver->captured, receiver->frames, receiver->turnovers, unchanged);
        if (!unchanged) return 1;
    }
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    size_t length = receiver->rowBytes * receiver->height;
    char header[1024];
    int count;
    if (consumerPath) count = snprintf(header, sizeof header,
        "{\"schema\":1,\"source\":\"native_writeback_gpu_consumer\",\"width\":%zu,\"height\":%zu,\"pixel_format\":%u,\"frames\":%u,\"verification_reference_blits\":%u,\"pixel_export\":false}\n",
        receiver->width, receiver->height, kCVPixelFormatType_32BGRA, receiver->captured, verifyCopy ? receiver->captured : 0);
    else count = snprintf(header, sizeof header,
        "{\"schema\":2,\"source\":\"native_writeback\",\"width\":%zu,\"height\":%zu,"
        "\"source_pixel_format\":%u,\"surface_id\":%u,\"transform_flags\":%llu,"
        "\"bgra_bytes\":%zu,\"bgra_bytes_per_row\":%zu,\"acquire_ns\":%llu,\"copy_ns\":%llu,"
        "\"setup_ns\":%llu,\"frame_ready_ns\":%llu,\"gpu_execution_ns\":%llu,\"frames_captured\":%u,"
        "\"presentation_time_value\":%lld,\"presentation_time_scale\":%d,\"presentation_time_flags\":%u,\"presentation_time_epoch\":%lld}\n",
        receiver->width, receiver->height, kCVPixelFormatType_32BGRA, receiver->surfaceID,
        (unsigned long long)receiver->transformFlags, length, receiver->rowBytes,
        (unsigned long long)((acquired - begin) * timebase.numer / timebase.denom),
        (unsigned long long)(receiver->copyTicks * timebase.numer / timebase.denom),
        (unsigned long long)((started - begin) * timebase.numer / timebase.denom),
        (unsigned long long)(((receiver->timings ? receiver->timings[0].arrival : receiver->arrivalTicks) - started) * timebase.numer / timebase.denom),
        (unsigned long long)receiver->gpuNanoseconds,
        receiver->captured,
        (long long)receiver->presentationTime.value, receiver->presentationTime.timescale,
        receiver->presentationTime.flags, (long long)receiver->presentationTime.epoch);
    if (count < 0 || (size_t)count >= sizeof header) {
        fprintf(stderr, "Writeback header serialization failed\n"); return 1;
    }
    int exportError = writeAll(header, (size_t)count);
    if (!exportError && !consumerPath) exportError = writeAll(receiver->pixels.contents, length);
    if (exportError) { fprintf(stderr, "Writeback export: %s\n", strerror(exportError)); return 1; }
    fprintf(stderr, "MIOS_COLOR %.*s\n", (int)colorData.length, (const char *)colorData.bytes);
    if (receiver->timings) {
        fprintf(stderr, "MIOS_CAPTURE {\"frames\":%u,\"elapsed_ns\":%llu,\"measurement_ns\":%llu,\"user_cpu_us\":%lld,\"system_cpu_us\":%lld,\"diagnostic\":%s,\"consumer\":\"%s\",\"gpu_delay_ms\":%u}\n",
            receiver->captured, (unsigned long long)((stopped - started) * timebase.numer / timebase.denom),
            (unsigned long long)((stopped - begin) * timebase.numer / timebase.denom),
            (long long)(usageAfter.ru_utime.tv_sec - usageBefore.ru_utime.tv_sec) * 1000000 + usageAfter.ru_utime.tv_usec - usageBefore.ru_utime.tv_usec,
            (long long)(usageAfter.ru_stime.tv_sec - usageBefore.ru_stime.tv_sec) * 1000000 + usageAfter.ru_stime.tv_usec - usageBefore.ru_stime.tv_usec,
            verifyCopy ? "true" : "false", consumerPath ? "direct_gpu" : "owned_copy", delayMilliseconds);
        for (unsigned i = 0; i < receiver->captured; ++i) {
            MIOSFrameTiming *timing = &receiver->timings[i];
            char hash[CC_SHA256_DIGEST_LENGTH * 2 + 1] = {0};
            if (verifyCopy || consumerPath) for (unsigned j = 0; j < sizeof timing->digest; ++j) snprintf(hash + j * 2, 3, "%02x", timing->digest[j]);
            fprintf(stderr, "MIOS_FRAME {\"index\":%u,\"arrival_ns\":%llu,\"submission_wait_ns\":%llu,\"gpu_ns\":%llu,\"callback_ns\":%llu,\"footprint\":%llu,\"pts_value\":%lld,\"pts_scale\":%d,\"pts_epoch\":%lld,\"surface_id\":%u,\"transform_flags\":%llu,\"sha256\":\"%s\"}\n",
                i, (unsigned long long)((timing->arrival - started) * timebase.numer / timebase.denom),
                (unsigned long long)(timing->copy * timebase.numer / timebase.denom), (unsigned long long)timing->gpu,
                (unsigned long long)(timing->callback * timebase.numer / timebase.denom), (unsigned long long)timing->footprint,
                (long long)timing->timestamp.value, timing->timestamp.timescale, (long long)timing->timestamp.epoch,
                timing->surface, (unsigned long long)timing->flags, hash);
        }
    }
    return 0;
}
