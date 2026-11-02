#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>
#import <mach/mach_time.h>
#import <unistd.h>

extern int writeAll(const void *, size_t);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);

static void hashPixels(const void *bytes, size_t width, size_t height, size_t rowBytes,
                       unsigned char digest[CC_SHA256_DIGEST_LENGTH]) {
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    for (size_t row = 0; row < height; ++row)
        CC_SHA256_Update(&context, (const uint8_t *)bytes + row * rowBytes, (CC_LONG)(width * 4));
    CC_SHA256_Final(digest, &context);
}

// Signatures inspected on the target. No encoder or movie writer is created.
@interface FigScreenCaptureConfiguration : NSObject
@property(nonatomic) CGSize size;
@property(nonatomic) uint32_t pixelFormat;
@property(nonatomic, copy) NSString *clientName;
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
    void *pixels;
    size_t width, height, rowBytes;
    uint32_t surfaceID, lastID;
    uint64_t transformFlags, copyTicks;
    int32_t error;
    bool finished, verify;
    unsigned turnovers;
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
- (void)dealloc { free(pixels); }
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)frame transformFlags:(uint64_t)flags {
    (void)controller;
    [condition lock];
    if (!finished || verify) {
        CVPixelBufferRef image = frame ? CMSampleBufferGetImageBuffer(frame) : NULL;
        IOSurfaceRef surface = image ? CVPixelBufferGetIOSurface(image) : NULL;
        if (!surface || !CMSampleBufferDataIsReady(frame)) {
            error = kCMSampleBufferError_DataFailed;
            fprintf(stderr, "Writeback sample is not a ready IOSurface\n");
        } else if (finished) {
            uint32_t current = IOSurfaceGetID(surface);
            if (current != lastID) ++turnovers;
            lastID = current;
        } else {
            width = CVPixelBufferGetWidth(image);
            height = CVPixelBufferGetHeight(image);
            rowBytes = CVPixelBufferGetBytesPerRow(image);
            uint32_t format = CVPixelBufferGetPixelFormatType(image);
            size_t length = rowBytes * height;
            if (width != 1620 || height != 2160 || format != kCVPixelFormatType_32BGRA ||
                IOSurfaceGetPixelFormat(surface) != kCVPixelFormatType_32BGRA || CVPixelBufferIsPlanar(image) ||
                rowBytes < width * 4 || length > 64 * 1024 * 1024 || CVPixelBufferGetDataSize(image) < length) {
                error = kCMSampleBufferError_InvalidMediaFormat;
                fprintf(stderr, "Unexpected writeback layout: %zux%zu format=0x%08x row=%zu\n", width, height, format, rowBytes);
            } else {
                error = CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
                if (!error) {
                    const void *source = CVPixelBufferGetBaseAddress(image);
                    pixels = source ? malloc(length) : NULL;
                    if (!pixels) {
                        error = kCMSampleBufferError_AllocationFailed;
                    } else {
                        if (verify) {
                            hashPixels(source, width, height, rowBytes, digest);
                            // Deliberately stall this callback only in the ownership experiment.
                            if (usleep(100000)) error = kCMSampleBufferError_DataCanceled;
                        }
                        uint64_t begin = mach_absolute_time();
                        memcpy(pixels, source, length);
                        copyTicks = mach_absolute_time() - begin;
                        surfaceID = lastID = IOSurfaceGetID(surface);
                        transformFlags = flags;
                        if (verify && !error) {
                            unsigned char after[CC_SHA256_DIGEST_LENGTH], copied[CC_SHA256_DIGEST_LENGTH];
                            hashPixels(source, width, height, rowBytes, after);
                            hashPixels(pixels, width, height, rowBytes, copied);
                            bool stable = !memcmp(digest, after, sizeof after) && !memcmp(digest, copied, sizeof copied);
                            fprintf(stderr, "Writeback callback pixels_stable=%d copy_matches=%d\n",
                                !memcmp(digest, after, sizeof after), !memcmp(digest, copied, sizeof copied));
                            if (!stable) error = kCMSampleBufferError_DataFailed;
                        }
                    }
                    CVReturn unlockError = CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
                    if (unlockError) error = unlockError;
                }
            }
        }
        finished = true;
        [condition signal];
    }
    [condition unlock];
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
    configuration.clientName = @"mios";
    MIOSFrameReceiver *receiver = [MIOSFrameReceiver new];
    FigScreenCaptureController *controller = [controllerClass screenCaptureControllerWithCaptureConfiguration:configuration];
    if (!configuration || !receiver || !controller) {
        fprintf(stderr, "Native writeback allocation failed\n"); return 1;
    }
    receiver->verify = verifyCopy;
    controller.delegate = receiver;
    [controller startCapture];
    [receiver->condition lock];
    NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (!receiver->finished && [receiver->condition waitUntilDate:deadline]) {}
    receiver->finished = true;
    uint64_t acquired = mach_absolute_time();
    if (verifyCopy && receiver->pixels && !receiver->error) {
        while (receiver->turnovers < 3 && !receiver->error && [receiver->condition waitUntilDate:deadline]) {}
        if (receiver->turnovers < 3) receiver->error = kCMSampleBufferError_DataFailed;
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
        hashPixels(receiver->pixels, receiver->width, receiver->height, receiver->rowBytes, after);
        bool unchanged = memcmp(receiver->digest, after, sizeof after) == 0;
        fprintf(stderr, "Writeback snapshot turnovers=%u pixels_unchanged=%d\n", receiver->turnovers, unchanged);
        if (!unchanged) return 1;
    }
    mach_timebase_info_data_t timebase;
    mach_timebase_info(&timebase);
    size_t length = receiver->rowBytes * receiver->height;
    char header[512];
    int count = snprintf(header, sizeof header,
        "{\"schema\":2,\"source\":\"native_writeback\",\"width\":%zu,\"height\":%zu,"
        "\"source_pixel_format\":%u,\"surface_id\":%u,\"transform_flags\":%llu,"
        "\"bgra_bytes\":%zu,\"bgra_bytes_per_row\":%zu,\"acquire_ns\":%llu,\"copy_ns\":%llu}\n",
        receiver->width, receiver->height, kCVPixelFormatType_32BGRA, receiver->surfaceID,
        (unsigned long long)receiver->transformFlags, length, receiver->rowBytes,
        (unsigned long long)((acquired - begin) * timebase.numer / timebase.denom),
        (unsigned long long)(receiver->copyTicks * timebase.numer / timebase.denom));
    if (count < 0 || (size_t)count >= sizeof header) {
        fprintf(stderr, "Writeback header serialization failed\n"); return 1;
    }
    int exportError = writeAll(header, (size_t)count);
    if (!exportError) exportError = writeAll(receiver->pixels, length);
    if (exportError) { fprintf(stderr, "Writeback export: %s\n", strerror(exportError)); return 1; }
    return 0;
}
