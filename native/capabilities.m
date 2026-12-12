#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <dlfcn.h>
#import <sys/sysctl.h>
#import <UIKit/UIScreen.h>
#import "capture.h"
#import "display.h"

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

NSDictionary *encoderTransferProperties(unsigned width, unsigned height) {
    unsigned codedWidth = MIOSCodedDimension(width), codedHeight = MIOSCodedDimension(height);
    if (codedWidth == width && codedHeight == height) return nil;
    // Pad odd dimensions instead of stretching or dropping native edge pixels.
    return @{(__bridge NSString *)kVTPixelTransferPropertyKey_ScalingMode:(__bridge NSString *)kVTScalingMode_Letterbox,
        (__bridge NSString *)kVTPixelTransferPropertyKey_DestinationCleanAperture:@{
            (__bridge NSString *)kCVImageBufferCleanApertureWidthKey:@(width),
            (__bridge NSString *)kCVImageBufferCleanApertureHeightKey:@(height),
            (__bridge NSString *)kCVImageBufferCleanApertureHorizontalOffsetKey:@(-((double)codedWidth - width) / 2),
            (__bridge NSString *)kCVImageBufferCleanApertureVerticalOffsetKey:@(-((double)codedHeight - height) / 2)}};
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
            cacheKey = @[@MIOS_COMMIT, @(model), @(build), @(display->width), @(display->height), @(display->maximumFPS)];
            NSDictionary *cached = [NSDictionary dictionaryWithContentsOfFile:cachePath];
            NSData *response = cached[@"response"];
            if ([cacheKey isEqual:cached[@"key"]] && [response isKindOfClass:NSData.class] && response.length)
                return writeAll(response.bytes, response.length);
        }
    }
    NSMutableArray *encoders = [NSMutableArray array];
    bool complete = true;
    OSType sourceFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSArray *heights = [[NSOrderedSet orderedSetWithArray:@[@(display->height), @(MAX(2u, display->height * 2 / 3) & ~1u), @(MAX(2u, display->height * 4 / 9) & ~1u)]] array];
    NSMutableOrderedSet *rates = [NSMutableOrderedSet orderedSetWithArray:@[@(display->maximumFPS), @(MAX(1u, display->maximumFPS / 2))]];
    if (display->maximumFPS > 30) [rates addObject:@30];
    NSMutableArray *bitrates = [NSMutableArray arrayWithArray:@[@10000000, @20000000, @40000000]];
    uint64_t estimate = (uint64_t)display->width * display->height * display->maximumFPS / 5;
    if (estimate > 40000000 && estimate <= UINT32_MAX) [bitrates addObject:@(estimate / 1000000 * 1000000)];
    const CFStringRef *requireHardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
    const CFStringRef *usingHardware = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
    if (requireHardware && usingHardware) for (NSNumber *codec in @[@(kCMVideoCodecType_H264), @(kCMVideoCodecType_HEVC)])
    for (NSNumber *height in heights) for (NSNumber *fps in rates.array) for (NSNumber *bitrate in bitrates) { @autoreleasepool {
        VTCompressionSessionRef session = NULL;
        bool lowLatency = codec.unsignedIntValue == kCMVideoCodecType_H264;
        NSMutableDictionary *specification = [@{(__bridge NSString *)*requireHardware:@YES} mutableCopy];
        if (lowLatency) {
            const CFStringRef *key = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_EnableLowLatencyRateControl");
            if (!key) { fprintf(stderr, "Native low-latency encoder control absent\n"); return 1; }
            specification[(__bridge NSString *)*key] = @YES;
        }
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(sourceFormat),
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        unsigned visibleHeight = height.unsignedIntValue, visibleWidth = MIOSScaledWidth(display->width, display->height, visibleHeight);
        if (visibleWidth < 2) continue;
        int32_t outputHeight = (int32_t)MIOSCodedDimension(visibleHeight), outputWidth = (int32_t)MIOSCodedDimension(visibleWidth);
        OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, outputWidth, outputHeight, codec.unsignedIntValue,
            (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, NULL, NULL, &session);
        NSMutableDictionary *entry = [@{@"codec":codec, @"create_status":@(status), @"requested_pixel_format":@(sourceFormat),
            @"width":@(visibleWidth), @"height":height, @"coded_width":@(outputWidth), @"coded_height":@(outputHeight), @"fps":fps, @"bitrate":bitrate, @"low_latency":@(lowLatency), @"available":@NO, @"hardware_required":@YES} mutableCopy];
        if (!status) {
            NSMutableDictionary *properties = [@{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
                (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
                (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:fps,
                (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:fps,
                (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:bitrate,
                (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(codec.unsignedIntValue == kCMVideoCodecType_H264 ? kVTProfileLevel_H264_High_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel)} mutableCopy];
            NSDictionary *transfer = encoderTransferProperties(visibleWidth, visibleHeight);
            if (transfer) properties[(__bridge NSString *)kVTCompressionPropertyKey_PixelTransferProperties] = transfer;
            status = VTSessionSetProperties(session, (__bridge CFDictionaryRef)properties);
            entry[@"configure_status"] = @(status);
            if (!status) status = VTCompressionSessionPrepareToEncodeFrames(session);
            entry[@"prepare_status"] = @(status);
            CFTypeRef hardware = NULL;
            OSStatus propertyStatus = VTSessionCopyProperty(session, *usingHardware,
                kCFAllocatorDefault, &hardware);
            entry[@"hardware_property_status"] = @(propertyStatus);
            bool accelerated = !propertyStatus && hardware && CFEqual(hardware, kCFBooleanTrue);
            entry[@"hardware_accelerated"] = hardware ? CFBridgingRelease(hardware) : [NSNull null];
            entry[@"available"] = !status && (accelerated || (lowLatency && propertyStatus == kVTPropertyNotSupportedErr)) ? @YES : @NO;
            CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
            entry[@"source_pool_present"] = @(pool != NULL);
        }
        if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
        complete &= [entry[@"available"] boolValue];
        [encoders addObject:entry];
    } }
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:@{@"protocol_version":@(MIOS_CAPTURE_PROTOCOL), @"display":@{@"native_width":@(display->width), @"native_height":@(display->height), @"maximum_fps":@(display->maximumFPS)},
        @"hardware_requirement_exported":@(requireHardware != NULL),
        @"hardware_status_exported":@(usingHardware != NULL), @"encoders":encoders} options:0 error:&error];
    if (!data) { fprintf(stderr, "Encoder capability serialization failed: %s\n", error.description.UTF8String); return 1; }
    // A failed probe can reflect temporary hardware contention rather than a missing mode.
    if (cacheKey && complete && encoders.count &&
        ![@{@"key":cacheKey, @"response":data} writeToURL:[NSURL fileURLWithPath:cachePath] error:NULL])
        fprintf(stderr, "MIOS_INFO Could not save encoder capability cache\n");
    int status = writeAll(data.bytes, data.length);
    if (status) { fprintf(stderr, "Encoder capability export: %s\n", strerror(status)); return 1; }
    return 0;
}
