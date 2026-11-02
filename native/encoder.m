#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <dlfcn.h>
#import <UIKit/UIScreen.h>

int inspectEncoderCompatibility(void) {
    NSError *loadError = nil;
    NSBundle *ui = [NSBundle bundleWithPath:@"/System/Library/Frameworks/UIKit.framework"];
    if (![ui loadAndReturnError:&loadError]) {
        fprintf(stderr, "Display capability framework: %s\n", loadError.description.UTF8String); return 1;
    }
    UIScreen *screen = [NSClassFromString(@"UIScreen") mainScreen];
    CGRect bounds = screen.nativeBounds;
    NSInteger maximumFPS = screen.maximumFramesPerSecond;
    if (!screen || bounds.size.width <= 0 || bounds.size.height <= 0 || maximumFPS <= 0) {
        fprintf(stderr, "Native display capabilities unavailable to this process\n"); return 1;
    }
    NSMutableArray *encoders = [NSMutableArray array];
#ifdef MIOS_DIAGNOSTICS
    OSType sourceFormat = kCVPixelFormatType_32BGRA;
    NSArray *heights = @[@2160], *rates = @[@60], *bitrates = @[@40000000];
#else
    if (bounds.size.width != 1620 || bounds.size.height != 2160 || maximumFPS != 60) {
        fprintf(stderr, "This capture component requires the target native display\n"); return 1;
    }
    OSType sourceFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSArray *heights = @[@2160, @1440, @960], *rates = @[@(maximumFPS), @(maximumFPS / 2)], *bitrates = @[@10000000, @20000000, @40000000];
#endif
    const CFStringRef *requireHardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
    const CFStringRef *usingHardware = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
    if (requireHardware && usingHardware) for (NSNumber *codec in @[@(kCMVideoCodecType_H264), @(kCMVideoCodecType_HEVC)])
    for (NSNumber *height in heights) for (NSNumber *fps in rates) for (NSNumber *bitrate in bitrates) { @autoreleasepool {
        VTCompressionSessionRef session = NULL;
        bool lowLatency = sourceFormat != kCVPixelFormatType_32BGRA && codec.unsignedIntValue == kCMVideoCodecType_H264;
        NSMutableDictionary *specification = [@{(__bridge NSString *)*requireHardware:@YES} mutableCopy];
        if (lowLatency) {
            const CFStringRef *key = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_EnableLowLatencyRateControl");
            if (!key) { fprintf(stderr, "Native low-latency encoder control absent\n"); return 1; }
            specification[(__bridge NSString *)*key] = @YES;
        }
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(sourceFormat),
            (__bridge NSString *)kCVPixelBufferWidthKey:@1620, (__bridge NSString *)kCVPixelBufferHeightKey:@2160,
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        int32_t outputHeight = height.intValue, outputWidth = outputHeight * 3 / 4;
        OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, outputWidth, outputHeight, codec.unsignedIntValue,
            (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, NULL, NULL, &session);
        NSMutableDictionary *entry = [@{@"codec":codec, @"create_status":@(status), @"requested_pixel_format":@(sourceFormat),
            @"width":@(outputWidth), @"height":height, @"fps":fps, @"bitrate":bitrate, @"low_latency":@(lowLatency), @"available":@NO, @"hardware_required":@YES} mutableCopy];
        if (!status) {
            NSDictionary *properties = @{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
                (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
                (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:fps,
                (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:fps,
                (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:bitrate,
                (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(codec.unsignedIntValue == kCMVideoCodecType_H264 ? kVTProfileLevel_H264_High_AutoLevel : kVTProfileLevel_HEVC_Main_AutoLevel)};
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
            entry[@"available"] = @(!status && (accelerated || (lowLatency && propertyStatus == kVTPropertyNotSupportedErr)));
            CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
            entry[@"source_pool_present"] = @(pool != NULL);
#ifdef MIOS_DIAGNOSTICS
            if (pool) entry[@"source_attributes"] = [(__bridge NSDictionary *)CVPixelBufferPoolGetPixelBufferAttributes(pool) description];
#endif
        }
        if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
        [encoders addObject:entry];
    } }
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:@{@"display":@{@"native_width":@(bounds.size.width), @"native_height":@(bounds.size.height), @"maximum_fps":@(maximumFPS)},
        @"encoded_frames":@0, @"hardware_requirement_exported":@(requireHardware != NULL),
        @"hardware_status_exported":@(usingHardware != NULL), @"encoders":encoders} options:0 error:&error];
    if (!data) { fprintf(stderr, "Encoder capability serialization failed: %s\n", error.description.UTF8String); return 1; }
    extern int writeAll(const void *, size_t);
    int status = writeAll(data.bytes, data.length);
    if (status) { fprintf(stderr, "Encoder capability export: %s\n", strerror(status)); return 1; }
    return 0;
}
