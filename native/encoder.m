#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <dlfcn.h>

int inspectEncoderCompatibility(void) {
    NSMutableArray *encoders = [NSMutableArray array];
    const CFStringRef *requireHardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
    const CFStringRef *usingHardware = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
    if (requireHardware && usingHardware) for (NSNumber *codec in @[@(kCMVideoCodecType_H264), @(kCMVideoCodecType_HEVC)]) {
        VTCompressionSessionRef session = NULL;
        NSDictionary *specification = @{(__bridge NSString *)*requireHardware:@YES};
        NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(kCVPixelFormatType_32BGRA),
            (__bridge NSString *)kCVPixelBufferWidthKey:@1620, (__bridge NSString *)kCVPixelBufferHeightKey:@2160,
            (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
        OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, 1620, 2160, codec.unsignedIntValue,
            (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, NULL, NULL, &session);
        NSMutableDictionary *entry = [@{@"codec":codec, @"create_status":@(status), @"requested_pixel_format":@(kCVPixelFormatType_32BGRA)} mutableCopy];
        if (!status) {
            status = VTCompressionSessionPrepareToEncodeFrames(session);
            entry[@"prepare_status"] = @(status);
            CFTypeRef hardware = NULL;
            OSStatus propertyStatus = VTSessionCopyProperty(session, *usingHardware,
                kCFAllocatorDefault, &hardware);
            entry[@"hardware_property_status"] = @(propertyStatus);
            if (hardware) entry[@"hardware_accelerated"] = CFBridgingRelease(hardware);
            CVPixelBufferPoolRef pool = VTCompressionSessionGetPixelBufferPool(session);
            entry[@"source_pool_present"] = @(pool != NULL);
            if (pool) entry[@"source_attributes"] = [(__bridge NSDictionary *)CVPixelBufferPoolGetPixelBufferAttributes(pool) description];
        }
        if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
        [encoders addObject:entry];
    }
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:@{@"encoded_frames":@0, @"hardware_requirement_exported":@(requireHardware != NULL),
        @"hardware_status_exported":@(usingHardware != NULL), @"encoders":encoders} options:0 error:&error];
    if (!data) { fprintf(stderr, "Encoder capability serialization failed: %s\n", error.description.UTF8String); return 1; }
    extern int writeAll(const void *, size_t);
    int status = writeAll(data.bytes, data.length);
    if (status) { fprintf(stderr, "Encoder capability export: %s\n", strerror(status)); return 1; }
    return 0;
}
