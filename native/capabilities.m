#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <dlfcn.h>
#import <sys/sysctl.h>
#import <UIKit/UIScreen.h>
#import "capture.h"
#import "display.h"

#ifndef MIOS_ENCODER_FINGERPRINT
#error The encoder capability cache must identify its build inputs.
#endif

const MIOSNativeDisplay *nativeDisplay(void) {
    static MIOSNativeDisplay display;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSError *error = nil;
        NSBundle *ui = [NSBundle bundleWithPath:@"/System/Library/Frameworks/UIKit.framework"];
        if (![ui loadAndReturnError:&error]) {
            fprintf(stderr, "Display capability framework: %s\n", error.description.UTF8String); return;
        }
        UIScreen *screen = [NSClassFromString(@"UIScreen") mainScreen];
        CGRect bounds = screen.nativeBounds;
        NSInteger fps = screen.maximumFramesPerSecond;
        if (!screen || bounds.size.width < 2 || bounds.size.height < 2 ||
            bounds.size.width >= UINT16_MAX || bounds.size.height >= UINT16_MAX || fps < 1 || fps > INT32_MAX ||
            bounds.size.width != (unsigned)bounds.size.width || bounds.size.height != (unsigned)bounds.size.height) {
            fprintf(stderr, "Invalid native display capabilities: %.0fx%.0f at %ld Hz\n", bounds.size.width, bounds.size.height, (long)fps); return;
        }
        display = (MIOSNativeDisplay){(unsigned)bounds.size.width, (unsigned)bounds.size.height, (unsigned)fps};
    });
    return display.width ? &display : NULL;
}

static NSDictionary *encoderProperties(unsigned width, unsigned height, NSNumber *fps, NSNumber *bitrate, bool hevc) {
    NSDictionary *base = @{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:fps,
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:fps,
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:bitrate,
        (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel)};
    unsigned codedWidth = MIOSCodedDimension(width), codedHeight = MIOSCodedDimension(height);
    if (codedWidth == width && codedHeight == height) return base;
    NSMutableDictionary *properties = [base mutableCopy];
    // Pad odd dimensions instead of stretching or dropping native edge pixels.
    properties[(__bridge NSString *)kVTCompressionPropertyKey_PixelTransferProperties] = @{(__bridge NSString *)kVTPixelTransferPropertyKey_ScalingMode:(__bridge NSString *)kVTScalingMode_Letterbox,
        (__bridge NSString *)kVTPixelTransferPropertyKey_DestinationCleanAperture:@{
            (__bridge NSString *)kCVImageBufferCleanApertureWidthKey:@(width),
            (__bridge NSString *)kCVImageBufferCleanApertureHeightKey:@(height),
            (__bridge NSString *)kCVImageBufferCleanApertureHorizontalOffsetKey:@(-((double)codedWidth - width) / 2),
            (__bridge NSString *)kCVImageBufferCleanApertureVerticalOffsetKey:@(-((double)codedHeight - height) / 2)}};
    return properties;
}

static struct EncoderControls {
    const CFStringRef *requireHardware, *usingHardware, *lowLatency;
} encoderControls(void) {
    static struct EncoderControls controls;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        controls.requireHardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
        controls.usingHardware = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
        controls.lowLatency = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_EnableLowLatencyRateControl");
    });
    return controls;
}

extern unsigned miosBurstTrial;

bool createHardwareEncoder(unsigned width, unsigned height, MIOSWireMode mode, VTCompressionOutputCallback callback,
    void *context, VTCompressionSessionRef *session) {
    const struct EncoderControls controls = encoderControls();
    bool lowLatency = mode.codec == kCMVideoCodecType_H264;
    if (!controls.requireHardware || !controls.usingHardware || (lowLatency && !controls.lowLatency)) {
        if (callback) fprintf(stderr, "Required native hardware encoder controls absent\n");
        return false;
    }
    NSMutableDictionary *specification = [@{(__bridge NSString *)*controls.requireHardware:@YES} mutableCopy];
    if (lowLatency) specification[(__bridge NSString *)*controls.lowLatency] = @YES;
    NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(MIOS_SOURCE_FORMAT),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
    OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, (int32_t)MIOSCodedDimension(width),
        (int32_t)MIOSCodedDimension(height), (CMVideoCodecType)mode.codec, (__bridge CFDictionaryRef)specification,
        (__bridge CFDictionaryRef)attributes, NULL, callback, context, session);
    if (status) {
        if (callback) fprintf(stderr, "Native hardware encoder creation: %d\n", status);
        return false;
    }
    NSDictionary *properties = encoderProperties(width, height, @((unsigned)mode.fps), @((unsigned)mode.bitrate), !lowLatency);
    status = VTSessionSetProperties(*session, (__bridge CFDictionaryRef)properties);
    if (!status && callback && lowLatency) {
        const unsigned seconds[] = {1, 2, 5, 10, 0};
        unsigned interval = seconds[miosBurstTrial] ? seconds[miosBurstTrial] * (unsigned)mode.fps : UINT16_MAX;
        NSNumber *limit = @(interval);
        OSStatus applied = VTSessionSetProperty(*session, kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFNumberRef)limit);
        CFTypeRef actual = NULL;
        OSStatus read = VTSessionCopyProperty(*session, kVTCompressionPropertyKey_MaxKeyFrameInterval, kCFAllocatorDefault, &actual);
        bool matched = !read && actual && CFEqual(actual, (__bridge CFNumberRef)limit);
        if (actual) CFRelease(actual);
        CFDictionaryRef supported = NULL;
        unsigned refresh = 0;
        if (!VTSessionCopySupportedPropertyDictionary(*session, &supported) && supported) {
            for (NSString *key in (__bridge NSDictionary *)supported) {
                if ([key rangeOfString:@"intra" options:NSCaseInsensitiveSearch].location != NSNotFound ||
                    [key rangeOfString:@"refresh" options:NSCaseInsensitiveSearch].location != NSNotFound) {
                    ++refresh;
                    fprintf(stderr, "MIOS_REFRESH_KEY %s\n", key.UTF8String);
                }
            }
        }
        if (supported) CFRelease(supported);
        fprintf(stderr, "MIOS_BURST_MODE %u %u %d %d %u\n", miosBurstTrial, refresh, applied, read, (unsigned)matched);
        if (applied || !matched) return false;
    }
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(*session);
    if (status) {
        if (callback) fprintf(stderr, "Native hardware encoder configuration: %d\n", status);
        return false;
    }
    CFTypeRef hardware = NULL;
    status = VTSessionCopyProperty(*session, *controls.usingHardware, kCFAllocatorDefault, &hardware);
    bool accelerated = !status && hardware && CFEqual(hardware, kCFBooleanTrue);
    if (hardware) CFRelease(hardware);
    if (lowLatency && status == kVTPropertyNotSupportedErr) {
        if (callback) fprintf(stderr, "MIOS_INFO Hardware was required at creation; the low-latency encoder's hardware-status query returned %d\n", status);
        return true;
    }
    if (!accelerated && callback) fprintf(stderr, "Required hardware encoding was not established: %d\n", status);
    return accelerated;
}

int exportCapabilities(NSString *cachePath) {
    const MIOSNativeDisplay *display = nativeDisplay();
    if (!display) return 1;
    Class configuration = NSClassFromString(@"FigScreenCaptureConfiguration");
    Class controller = NSClassFromString(@"FigScreenCaptureController");
    if (![configuration instancesRespondToSelector:@selector(setSize:)] ||
        ![configuration instancesRespondToSelector:@selector(setMinFrameInterval:)] ||
        ![configuration instancesRespondToSelector:@selector(setPixelFormat:)] ||
        ![configuration instancesRespondToSelector:@selector(setImagePoolSize:)] ||
        ![configuration instancesRespondToSelector:@selector(setIncludePrivateContent:)] ||
        ![configuration instancesRespondToSelector:@selector(setClientName:)] ||
        ![controller respondsToSelector:@selector(screenCaptureControllerWithCaptureConfiguration:)]) {
        fprintf(stderr, "Native display writeback interfaces are unavailable on this OS\n"); return 1;
    }
    extern int writeAll(const void *, size_t);
    NSArray *cacheKey = nil;
    if (cachePath) {
        char model[128], build[128];
        size_t modelSize = sizeof model, buildSize = sizeof build;
        if (!sysctlbyname("hw.machine", model, &modelSize, NULL, 0) &&
            !sysctlbyname("kern.osversion", build, &buildSize, NULL, 0)) {
            cacheKey = @[@MIOS_ENCODER_FINGERPRINT, @(model), @(build), @(display->width), @(display->height), @(display->maximumFPS)];
            NSDictionary *cached = [NSDictionary dictionaryWithContentsOfFile:cachePath];
            NSData *response = cached[@"response"];
            if ([cacheKey isEqual:cached[@"key"]] && [response isKindOfClass:NSData.class] && response.length == sizeof(MIOSWireCapabilities))
                return writeAll(response.bytes, response.length);
        }
    }
    MIOSWireCapabilities result = { .version=MIOS_CAPTURE_PROTOCOL, .width=display->width,
        .height=display->height, .maximum_fps=display->maximumFPS };
    bool complete = true;
    NSOrderedSet *heights = [NSOrderedSet orderedSetWithArray:@[@(display->height), @(MAX(2u, display->height * 2 / 3) & ~1u), @(MAX(2u, display->height * 4 / 9) & ~1u)]];
    NSMutableOrderedSet *rates = [NSMutableOrderedSet orderedSetWithArray:@[@(display->maximumFPS), @(MAX(1u, display->maximumFPS / 2))]];
    if (display->maximumFPS > 30) [rates addObject:@30];
    NSMutableArray *bitrates = [NSMutableArray arrayWithArray:@[@10000000, @20000000, @40000000]];
    uint64_t estimate = (uint64_t)display->width * display->height * display->maximumFPS / 5;
    if (estimate > 40000000 && estimate <= UINT32_MAX) [bitrates addObject:@(estimate / 1000000 * 1000000)];
    const struct EncoderControls controls = encoderControls();
    if (controls.requireHardware && controls.usingHardware) {
        if (!controls.lowLatency) { fprintf(stderr, "Native low-latency encoder control absent\n"); return 1; }
        for (NSNumber *codec in @[@(kCMVideoCodecType_H264), @(kCMVideoCodecType_HEVC)])
        for (NSNumber *height in heights) for (NSNumber *fps in rates) for (NSNumber *bitrate in bitrates) { @autoreleasepool {
            unsigned visibleHeight = height.unsignedIntValue, visibleWidth = MIOSScaledWidth(display->width, display->height, visibleHeight);
            if (visibleWidth < 2) continue;
            const MIOSWireMode mode = {codec.unsignedIntValue, visibleHeight, fps.unsignedIntValue, bitrate.unsignedIntValue};
            VTCompressionSessionRef session = NULL;
            bool available = createHardwareEncoder(visibleWidth, visibleHeight, mode, NULL, NULL, &session);
            if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
            complete &= available;
            if (available) {
                if (result.count == MIOS_MAX_ENCODER_MODES) return 1;
                result.modes[result.count++] = mode;
            }
        } }
    }
    // A failed probe can reflect temporary hardware contention rather than a missing mode.
    if (cacheKey && complete && result.count &&
        ![@{@"key":cacheKey, @"response":[NSData dataWithBytes:&result length:sizeof result]}
            writeToURL:[NSURL fileURLWithPath:cachePath] error:NULL])
        fprintf(stderr, "MIOS_INFO Could not save encoder capability cache\n");
    int status = writeAll(&result, sizeof result);
    if (status) { fprintf(stderr, "Encoder capability export: %s\n", strerror(status)); return 1; }
    return 0;
}
