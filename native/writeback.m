#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <CommonCrypto/CommonDigest.h>

extern int writeAll(const void *, size_t);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern void IOSurfaceIncrementUseCount(IOSurfaceRef);
extern void IOSurfaceDecrementUseCount(IOSurfaceRef);
extern int32_t IOSurfaceGetUseCount(IOSurfaceRef);
extern Boolean IOSurfaceIsInUse(IOSurfaceRef);

static void hashPixels(const void *bytes, size_t width, size_t height, size_t rowBytes,
                       unsigned char digest[CC_SHA256_DIGEST_LENGTH]) {
    CC_SHA256_CTX context;
    CC_SHA256_Init(&context);
    for (size_t row = 0; row < height; ++row)
        CC_SHA256_Update(&context, (const uint8_t *)bytes + row * rowBytes, (CC_LONG)(width * 4));
    CC_SHA256_Final(digest, &context);
}

// Signatures inspected on the target, including CMTime passed by value.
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
    CMSampleBufferRef sample;
    int32_t error;
    bool finished, verify;
    uint32_t heldID, lastID;
    uint64_t transformFlags;
    unsigned turnovers;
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
- (void)dealloc {
    if (sample) {
        IOSurfaceDecrementUseCount(CVPixelBufferGetIOSurface(CMSampleBufferGetImageBuffer(sample)));
        CFRelease(sample);
    }
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)frame transformFlags:(uint64_t)flags {
    (void)controller;
    [condition lock];
    if (!finished || verify) {
        CVPixelBufferRef image = frame ? CMSampleBufferGetImageBuffer(frame) : NULL;
        IOSurfaceRef surface = image ? CVPixelBufferGetIOSurface(image) : NULL;
        if (!surface || !CMSampleBufferDataIsReady(frame)) {
            error = -1;
            fprintf(stderr, "Writeback sample is not a ready IOSurface\n");
        } else if (!finished) {
            sample = (CMSampleBufferRef)CFRetain(frame);
            IOSurfaceIncrementUseCount(surface);
            heldID = lastID = IOSurfaceGetID(surface);
            transformFlags = flags;
        } else {
            uint32_t current = IOSurfaceGetID(surface);
            if (current != lastID) ++turnovers;
            lastID = current;
        }
        finished = true;
        [condition signal];
    }
    [condition unlock];
}
- (void)screenCaptureController:(id)controller didFailWithStatus:(int32_t)status {
    (void)controller;
    [condition lock];
    error = status ? status : -1;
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

int captureWriteback(bool verifyLease) {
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
    receiver->verify = verifyLease;
    controller.delegate = receiver;
    [controller startCapture];
    int status = 1;
    CVPixelBufferRef image = NULL;
    bool locked = false;
    do {
        [receiver->condition lock];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5];
        while (!receiver->finished && [receiver->condition waitUntilDate:deadline]) {}
        receiver->finished = true;
        int32_t sourceError = receiver->error;
        [receiver->condition unlock];
        if (sourceError || !receiver->sample) {
            fprintf(stderr, "Native writeback failed or timed out: %d\n", sourceError); break;
        }
        image = CMSampleBufferGetImageBuffer(receiver->sample);
        size_t width = CVPixelBufferGetWidth(image), height = CVPixelBufferGetHeight(image);
        size_t rowBytes = CVPixelBufferGetBytesPerRow(image), length = rowBytes * height;
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(image);
        uint32_t format = CVPixelBufferGetPixelFormatType(image);
        if (width != 1620 || height != 2160 || format != kCVPixelFormatType_32BGRA ||
            IOSurfaceGetPixelFormat(surface) != kCVPixelFormatType_32BGRA ||
            CVPixelBufferIsPlanar(image) || rowBytes < width * 4 || CVPixelBufferGetDataSize(image) < length) {
            fprintf(stderr, "Unexpected writeback layout: %zux%zu format=0x%08x row=%zu\n", width, height, format, rowBytes); break;
        }
        CVReturn result = CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        if (result) { fprintf(stderr, "Writeback read lock: %d\n", result); break; }
        locked = true;
        const void *bytes = CVPixelBufferGetBaseAddress(image);
        if (!bytes) { fprintf(stderr, "Writeback CPU mapping absent\n"); break; }
        if (verifyLease) {
            unsigned char before[CC_SHA256_DIGEST_LENGTH], after[CC_SHA256_DIGEST_LENGTH];
            hashPixels(bytes, width, height, rowBytes, before);
            result = CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            locked = false;
            if (result) { fprintf(stderr, "Writeback read unlock: %d\n", result); break; }
            [receiver->condition lock];
            deadline = [NSDate dateWithTimeIntervalSinceNow:5];
            while (receiver->turnovers < 3 && !receiver->error && [receiver->condition waitUntilDate:deadline]) {}
            unsigned turnovers = receiver->turnovers;
            sourceError = receiver->error;
            [receiver->condition unlock];
            if (sourceError || turnovers < 3) {
                fprintf(stderr, "Writeback ownership test inconclusive: error=%d turnovers=%u\n", sourceError, turnovers); break;
            }
            result = CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
            if (result) { fprintf(stderr, "Writeback second read lock: %d\n", result); break; }
            locked = true;
            bytes = CVPixelBufferGetBaseAddress(image);
            hashPixels(bytes, width, height, rowBytes, after);
            bool unchanged = memcmp(before, after, sizeof before) == 0;
            fprintf(stderr, "Writeback retained surface=%u turnovers=%u pixels_unchanged=%d local_uses=%d in_use=%d\n",
                receiver->heldID, turnovers, unchanged, IOSurfaceGetUseCount(surface), IOSurfaceIsInUse(surface));
            if (!unchanged) break;
        }
        controller.delegate = nil;
        [controller stopCapture];
        char header[512];
        int count = snprintf(header, sizeof header,
            "{\"schema\":2,\"source\":\"native_writeback\",\"width\":%zu,\"height\":%zu,"
            "\"source_pixel_format\":%u,\"surface_id\":%u,\"transform_flags\":%llu,"
            "\"bgra_bytes\":%zu,\"bgra_bytes_per_row\":%zu}\n",
            width, height, IOSurfaceGetPixelFormat(surface), IOSurfaceGetID(surface),
            (unsigned long long)receiver->transformFlags, length, rowBytes);
        if (count < 0 || (size_t)count >= sizeof header) {
            fprintf(stderr, "Writeback header serialization failed\n"); break;
        }
        int exportError = writeAll(header, (size_t)count);
        if (!exportError) exportError = writeAll(bytes, length);
        if (exportError) { fprintf(stderr, "Writeback export: %s\n", strerror(exportError)); break; }
        status = 0;
    } while (0);
    controller.delegate = nil;
    [controller stopCapture];
    if (locked) {
        CVReturn result = CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        if (result) { fprintf(stderr, "Writeback read unlock: %d\n", result); status = 1; }
    }
    return status;
}
