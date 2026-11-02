#import "display.h"
#import "capture.h"
#import <VideoToolbox/VideoToolbox.h>
#ifdef MIOS_DIAGNOSTICS
#import <Metal/Metal.h>
#endif
#import <mach/mach_time.h>
#import <dlfcn.h>
#import <errno.h>
#import <fcntl.h>
#import <unistd.h>
#import <sys/resource.h>
#import <mach/mach.h>

extern int writeAll(const void *, size_t);
extern void cancelOutput(void);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);

typedef struct {
    MIOSWireFrame wire;
    CMSampleBufferRef source;
    CMSampleBufferRef encoded;
#ifdef MIOS_DIAGNOSTICS
    uint64_t submit_ns, copy_ns, export_ns, acknowledge_ns;
    uint32_t surfaceID;
#endif
    bool finished;
} MIOSEncodeFrame;

typedef enum { MIOSReadCommand, MIOSReadBitrate, MIOSReadMode, MIOSReadClock } MIOSControlKind;
typedef union { uint64_t word; MIOSWireMode mode; } MIOSControlData;

static uint64_t nowNS(void) {
    static mach_timebase_info_data_t scale;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ mach_timebase_info(&scale); });
    return mach_absolute_time() * scale.numer / scale.denom;
}

static OSStatus parameterSet(CMVideoFormatDescriptionRef format, size_t index, const uint8_t **bytes,
                              size_t *length, size_t *count, int *headerLength) {
    if (CMFormatDescriptionGetMediaSubType(format) == kCMVideoCodecType_HEVC)
        return CMVideoFormatDescriptionGetHEVCParameterSetAtIndex(format, index, bytes, length, count, headerLength);
    return CMVideoFormatDescriptionGetH264ParameterSetAtIndex(format, index, bytes, length, count, headerLength);
}

static int exportAccessUnit(CMSampleBufferRef sample, MIOSWireFrame *wire) {
    CMVideoFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(sample);
    if (!format || !data || !CMSampleBufferDataIsReady(sample) || CMSampleBufferGetNumSamples(sample) != 1) return EINVAL;
    CMVideoDimensions dimensions = CMVideoFormatDescriptionGetDimensions(format);
    if (dimensions.width != wire->width || dimensions.height != wire->height) return EINVAL;
    CFArrayRef attachments = CMSampleBufferGetSampleAttachmentsArray(sample, false);
    CFDictionaryRef attachment = attachments && CFArrayGetCount(attachments) ? CFArrayGetValueAtIndex(attachments, 0) : NULL;
    wire->keyframe = !attachment || !CFDictionaryContainsKey(attachment, kCMSampleAttachmentKey_NotSync) ||
        CFDictionaryGetValue(attachment, kCMSampleAttachmentKey_NotSync) == kCFBooleanFalse;
    size_t sets = 0, length = 0, total = CMBlockBufferGetDataLength(data);
    const uint8_t *bytes = NULL;
    int headerLength = 0;
    if (parameterSet(format, 0, &bytes, &length, &sets, &headerLength) || headerLength != 4) return EINVAL;
    if (wire->keyframe) for (size_t i = 0; i < sets; ++i) {
        if (parameterSet(format, i, &bytes, &length, NULL, NULL) || length > MIOS_MAX_ACCESS_UNIT) return EINVAL;
        total += 4 + length;
    }
    if (!total || total > MIOS_MAX_ACCESS_UNIT) return EOVERFLOW;
    wire->bytes = (uint32_t)total;
    int error = writeAll(wire, sizeof *wire);
    const uint8_t start[] = {0, 0, 0, 1};
    if (wire->keyframe) for (size_t i = 0; i < sets && !error; ++i) {
        if (parameterSet(format, i, &bytes, &length, NULL, NULL)) return EINVAL;
        error = writeAll(start, sizeof start);
        if (!error) error = writeAll(bytes, length);
    }
    size_t offset = 0, encodedLength = CMBlockBufferGetDataLength(data);
    while (!error && offset < encodedLength) {
        uint32_t nal;
        if (encodedLength - offset < 4 || CMBlockBufferCopyDataBytes(data, offset, 4, &nal)) return EINVAL;
        size_t remaining = CFSwapInt32BigToHost(nal);
        offset += 4;
        if (!remaining || remaining > encodedLength - offset) return EINVAL;
        error = writeAll(start, sizeof start);
        while (!error && remaining) {
            size_t contiguous = 0;
            char *pointer = NULL;
            if (CMBlockBufferGetDataPointer(data, offset, &contiguous, NULL, &pointer) || !pointer || !contiguous) return EINVAL;
            size_t count = MIN(contiguous, remaining);
            error = writeAll(pointer, count);
            offset += count;
            remaining -= count;
        }
    }
    return error;
}

@interface MIOSVideoEncoder : NSObject {
@public
    NSCondition *condition;
    dispatch_queue_t outputQueue;
    VTCompressionSessionRef session;
#ifdef MIOS_DIAGNOSTICS
    CVPixelBufferRef owned;
    id<MTLDevice> device;
    id<MTLCommandQueue> queue;
    id<MTLTexture> destination;
    MTLTextureDescriptor *descriptor;
#endif
    MIOSEncodeFrame *frames;
    NSDictionary *formatAttachments;
    unsigned target, capacity, outputWidth, outputHeight, inFlight, peakInFlight, limit, bitrate, expectedFPS;
    uint64_t submitted, completed, acknowledged, skipped, sequenceBase;
    MIOSCaptureSettings *settings;
    CMVideoCodecType codec;
    OSType sourceFormat;
    bool submitting, consumerACKs, stopping;
    int32_t error;
}
- (void)output:(CMSampleBufferRef)sample status:(OSStatus)status flags:(VTEncodeInfoFlags)flags frame:(MIOSEncodeFrame *)frame;
- (void)drainOutput;
- (int)reportResources;
- (void)applyBitrate:(unsigned)value;
- (void)applyMode:(MIOSWireMode)mode;
@end

static void encoded(void *reference, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    @autoreleasepool { [(__bridge MIOSVideoEncoder *)reference output:sample status:status flags:flags frame:source]; }
}

@implementation MIOSVideoEncoder
- (instancetype)init {
    self = [super init];
    if (self) {
        condition = [NSCondition new];
        outputQueue = dispatch_queue_create("mios.encoded-output", DISPATCH_QUEUE_SERIAL);
    }
    return self;
}
- (void)dealloc {
    if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
#ifdef MIOS_DIAGNOSTICS
    if (owned) CFRelease(owned);
#endif
    if (frames) for (unsigned i = 0; i < capacity; ++i) {
        if (frames[i].source) CFRelease(frames[i].source);
        if (frames[i].encoded) CFRelease(frames[i].encoded);
    }
    free(frames);
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)sample transformFlags:(uint64_t)flags {
    (void)controller;
    @autoreleasepool {
        uint64_t arrival = nowNS();
        [condition lock];
        if (error || stopping || (target && submitted == target)) { [condition unlock]; return; }
        CVPixelBufferRef image = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
        CMTime pts = sample ? CMSampleBufferGetPresentationTimeStamp(sample) : kCMTimeInvalid;
        IOSurfaceRef surface = image ? CVPixelBufferGetIOSurface(image) : NULL;
        if (!surface || !CMSampleBufferDataIsReady(sample) || !CMTIME_IS_NUMERIC(pts) || pts.epoch ||
            CVPixelBufferGetWidth(image) != 1620 || CVPixelBufferGetHeight(image) != 2160 ||
            CVPixelBufferGetPixelFormatType(image) != sourceFormat || IOSurfaceGetPixelFormat(surface) != sourceFormat) {
            error = kCMSampleBufferError_InvalidMediaFormat;
            fprintf(stderr, "Unexpected encoder source: cv=0x%08x surface=0x%08x\n", image ? CVPixelBufferGetPixelFormatType(image) : 0, surface ? IOSurfaceGetPixelFormat(surface) : 0);
            [condition signal]; [condition unlock]; return;
        }
        if (inFlight == limit || submitting) { ++skipped; [condition unlock]; return; }
        int64_t timestamp = CMTimeConvertScale(pts, 1000000000, kCMTimeRoundingMethod_Default).value;
        if (submitted && timestamp <= frames[(submitted - 1) % capacity].wire.presentation_ns) {
            error = kCMSampleBufferError_InvalidMediaFormat;
            [condition signal]; [condition unlock]; return;
        }
        MIOSEncodeFrame *frame = &frames[submitted++ % capacity];
        *frame = (MIOSEncodeFrame){0};
        frame->source = (CMSampleBufferRef)CFRetain(sample);
#ifdef MIOS_DIAGNOSTICS
        frame->surfaceID = IOSurfaceGetID(surface);
#endif
        frame->wire = (MIOSWireFrame){.magic=MIOS_FRAME_MAGIC, .sequence=sequenceBase + submitted - 1, .presentation_ns=timestamp,
            .arrival_ns=arrival, .codec=codec, .width=(uint16_t)outputWidth, .height=(uint16_t)outputHeight, .transform_flags=flags};
        ++inFlight;
        peakInFlight = MAX(peakInFlight, inFlight);
        submitting = true;
        [condition unlock];
        OSStatus colorStatus = noErr;
        if (frame->wire.sequence == sequenceBase) {
            CFStringRef inputKeys[] = {kCVImageBufferColorPrimariesKey, kCVImageBufferTransferFunctionKey, kCVImageBufferYCbCrMatrixKey};
            CFStringRef outputKeys[] = {kVTCompressionPropertyKey_ColorPrimaries, kVTCompressionPropertyKey_TransferFunction, kVTCompressionPropertyKey_YCbCrMatrix};
            for (unsigned i = 0; i < 3 && !colorStatus; ++i) {
                CFTypeRef value = CVBufferCopyAttachment(image, inputKeys[i], NULL);
                if (value) { colorStatus = VTSessionSetProperty(session, outputKeys[i], value); CFRelease(value); }
                else colorStatus = kCMSampleBufferError_InvalidMediaFormat;
            }
        }
        bool copied = true;
#ifdef MIOS_DIAGNOSTICS
        if (owned) {
            uint64_t begin = nowNS();
            id<MTLTexture> texture = [device newTextureWithDescriptor:descriptor iosurface:surface plane:0];
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
            copied = texture && blit;
            if (copied) {
                [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                    sourceSize:MTLSizeMake(1620, 2160, 1) toTexture:destination destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
                [blit endEncoding]; [command commit]; [command waitUntilCompleted];
                copied = command.status == MTLCommandBufferStatusCompleted;
                if (!copied) fprintf(stderr, "Encoder reference blit failed: %s\n", command.error.description.UTF8String);
                CVBufferPropagateAttachments(image, owned);
            }
            frame->copy_ns = nowNS() - begin;
            image = owned;
        }
#endif
        frame->wire.encode_start_ns = nowNS();
        VTEncodeInfoFlags information = 0;
        OSStatus status = colorStatus ? colorStatus : copied ? VTCompressionSessionEncodeFrame(session, image, pts, kCMTimeInvalid, NULL, frame, &information) : kCMSampleBufferError_DataFailed;
#ifdef MIOS_DIAGNOSTICS
        uint64_t returned = nowNS();
#endif
        [condition lock];
#ifdef MIOS_DIAGNOSTICS
        frame->submit_ns = returned - frame->wire.encode_start_ns;
#endif
        submitting = false;
        if (status || (information & kVTEncodeInfo_FrameDropped)) {
            error = status ? status : kCMSampleBufferError_DataFailed;
            if (frame->source) { CFRelease(frame->source); frame->source = NULL; }
            if (!frame->finished) { frame->finished = true; --inFlight; }
        }
        [condition broadcast];
        [condition unlock];
    }
}
- (void)output:(CMSampleBufferRef)sample status:(OSStatus)status flags:(VTEncodeInfoFlags)flags frame:(MIOSEncodeFrame *)frame {
    frame->wire.encode_end_ns = nowNS();
    [condition lock];
    CMSampleBufferRef source = frame->source;
    frame->source = NULL;
    bool cancelled = frame->finished;
    if (!cancelled) {
        if (status || (flags & kVTEncodeInfo_FrameDropped) || !sample) {
            error = status ? status : kCMSampleBufferError_DataFailed;
            frame->finished = true;
            --inFlight;
            [condition signal];
        } else frame->encoded = (CMSampleBufferRef)CFRetain(sample);
    }
    [condition unlock];
    if (source) CFRelease(source);
    if (cancelled) return;
    dispatch_async(outputQueue, ^{ @autoreleasepool { [self drainOutput]; } });
}
- (void)drainOutput {
    for (;;) {
        [condition lock];
        if (error || completed == submitted || !frames[completed % capacity].encoded) { [condition unlock]; return; }
        MIOSEncodeFrame *frame = &frames[completed % capacity];
        CMSampleBufferRef sample = frame->encoded;
        frame->encoded = NULL;
        [condition unlock];
        if (frame->wire.sequence == sequenceBase) formatAttachments = (__bridge NSDictionary *)CMFormatDescriptionGetExtensions(CMSampleBufferGetFormatDescription(sample));
#ifdef MIOS_DIAGNOSTICS
        uint64_t begin = nowNS();
#endif
        int exportError = exportAccessUnit(sample, &frame->wire);
#ifdef MIOS_DIAGNOSTICS
        frame->export_ns = nowNS() - begin;
#endif
        CFRelease(sample);
        [condition lock];
        if (exportError) {
            if (!error) error = exportError;
            fprintf(stderr, "Access-unit export failed: %d\n", exportError);
        } else ++completed;
        frame->finished = true;
        if (consumerACKs) inFlight = submitted - MIN(completed, acknowledged);
        else --inFlight;
        [condition signal];
        [condition unlock];
        if (exportError) return;
    }
}
- (void)screenCaptureController:(id)controller didFailWithStatus:(int32_t)status {
    (void)controller;
    [condition lock]; error = status ? status : kCMSampleBufferError_DataFailed; [condition signal]; [condition unlock];
}
- (int)reportResources {
    task_vm_info_data_t memory;
    mach_msg_type_number_t size = TASK_VM_INFO_COUNT;
    kern_return_t status = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &size);
    if (status) return status;
    struct rusage usage;
    if (getrusage(RUSAGE_SELF, &usage)) return errno;
    fprintf(stderr, "MIOS_RESOURCES {\"native_ns\":%llu,\"footprint_bytes\":%llu,\"user_cpu_ns\":%llu,\"system_cpu_ns\":%llu,\"submitted\":%llu,\"completed\":%llu,\"acknowledged\":%llu,\"inflight\":%u}\n",
        (unsigned long long)nowNS(), (unsigned long long)memory.phys_footprint,
        (unsigned long long)usage.ru_utime.tv_sec * 1000000000 + (unsigned long long)usage.ru_utime.tv_usec * 1000,
        (unsigned long long)usage.ru_stime.tv_sec * 1000000000 + (unsigned long long)usage.ru_stime.tv_usec * 1000,
        (unsigned long long)submitted, (unsigned long long)completed, (unsigned long long)acknowledged, inFlight);
    return 0;
}
// Control methods hold condition, releasing it only while a VT API call is active.
- (void)applyBitrate:(unsigned)value {
    if (error) return;
    if (stopping) {
        if (settings && settings->reconfigure) settings->bitrate = value;
        else error = EPROTO;
        return;
    }
    if (value != bitrate) {
        while (submitting && !error) [condition wait];
        if (error) return;
        submitting = true;
        [condition unlock];
        NSNumber *number = @(value);
        OSStatus changed = VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)number);
        [condition lock];
        submitting = false;
        if (changed && !error) error = changed;
        if (!changed) bitrate = value;
        [condition broadcast];
        if (changed) return;
    }
    if (settings) settings->bitrate = bitrate;
    unsigned applied = bitrate;
    dispatch_async(outputQueue, ^{ fprintf(stderr, "MIOS_BITRATE {\"bitrate\":%u}\n", applied); });
}
- (void)applyMode:(MIOSWireMode)mode {
    if (error) return;
    if (!settings || (stopping && !settings->reconfigure) ||
        (mode.codec != kCMVideoCodecType_H264 && mode.codec != kCMVideoCodecType_HEVC) ||
        mode.height < 64 || mode.height > 2160 || mode.height % 8 || (mode.fps != 30 && mode.fps != 60) ||
        mode.bitrate < 100000 || mode.bitrate > 200000000) { error = EPROTO; return; }
    if (!stopping && mode.codec == codec && mode.height == outputHeight && mode.fps == expectedFPS) {
        [self applyBitrate:(unsigned)mode.bitrate];
        return;
    }
    settings->height = (unsigned)mode.height;
    settings->fps = (unsigned)mode.fps;
    settings->bitrate = (unsigned)mode.bitrate;
    settings->hevc = mode.codec == kCMVideoCodecType_HEVC;
    settings->reconfigure = true;
    stopping = true;
}
- (void)screenCaptureControllerDidReceiveClearScreen:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled]; }
- (void)screenCaptureControllerMediaServicesWereReset:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataFailed]; }
- (void)screenCaptureControllerWasPreempted:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled]; }
@end

int captureEncodedFrames(unsigned count, bool copyInput, bool hevc, unsigned height, unsigned fps, unsigned bitrate, unsigned limit, bool lowLatency, bool nv12, bool consumerACKs, MIOSCaptureSettings *settings) {
    MIOSVideoEncoder *receiver = [MIOSVideoEncoder new];
    receiver->target = count;
    receiver->capacity = count ? count : limit;
    receiver->limit = limit;
    receiver->bitrate = bitrate;
    receiver->expectedFPS = fps;
    receiver->settings = settings;
    receiver->sequenceBase = settings ? settings->sequence : 0;
    receiver->consumerACKs = consumerACKs;
    receiver->outputWidth = height * 3 / 4;
    receiver->outputHeight = height;
    receiver->codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
    receiver->sourceFormat = nv12 ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA;
    receiver->frames = calloc(receiver->capacity, sizeof(MIOSEncodeFrame));
    if (!receiver->frames) { fprintf(stderr, "Encoder measurement allocation failed\n"); return 1; }
    const CFStringRef *requireHardware = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder");
    const CFStringRef *usingHardware = dlsym(RTLD_DEFAULT, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
    if (!requireHardware || !usingHardware) { fprintf(stderr, "Required native hardware encoder controls absent\n"); return 1; }
    NSMutableDictionary *specification = [@{(__bridge NSString *)*requireHardware:@YES} mutableCopy];
    if (lowLatency) {
        const CFStringRef *lowLatencyKey = dlsym(RTLD_DEFAULT, "kVTVideoEncoderSpecification_EnableLowLatencyRateControl");
        if (!lowLatencyKey) { fprintf(stderr, "Native low-latency encoder control absent\n"); return 1; }
        specification[(__bridge NSString *)*lowLatencyKey] = @YES;
    }
    NSDictionary *attributes = @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(receiver->sourceFormat),
        (__bridge NSString *)kCVPixelBufferWidthKey:@1620, (__bridge NSString *)kCVPixelBufferHeightKey:@2160,
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
    OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, (int32_t)receiver->outputWidth, (int32_t)height,
        receiver->codec, (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, encoded, (__bridge void *)receiver, &receiver->session);
    if (status) { fprintf(stderr, "Native hardware encoder creation: %d\n", status); return 1; }
    NSDictionary *properties = @{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:@(fps),
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:@(fps),
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:@(bitrate),
        (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel)};
    status = VTSessionSetProperties(receiver->session, (__bridge CFDictionaryRef)properties);
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(receiver->session);
    if (status) { fprintf(stderr, "Native hardware encoder configuration: %d\n", status); return 1; }
    CFTypeRef hardware = NULL;
    status = VTSessionCopyProperty(receiver->session, *usingHardware, kCFAllocatorDefault, &hardware);
    bool accelerated = !status && hardware && CFEqual(hardware, kCFBooleanTrue);
    if (hardware) CFRelease(hardware);
    OSStatus hardwarePropertyStatus = status;
    if ((!status && !accelerated) || (status && (!lowLatency || status != kVTPropertyNotSupportedErr))) { fprintf(stderr, "Required hardware encoding was not established: %d\n", status); return 1; }
    if (hardwarePropertyStatus) fprintf(stderr, "Hardware was required at creation; the low-latency encoder's hardware-status query returned %d\n", hardwarePropertyStatus);
#ifdef MIOS_DIAGNOSTICS
    if (copyInput) {
        status = CVPixelBufferCreate(kCFAllocatorDefault, 1620, 2160, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)attributes, &receiver->owned);
        receiver->device = MTLCreateSystemDefaultDevice();
        receiver->queue = [receiver->device newCommandQueue];
        receiver->descriptor = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:1620 height:2160 mipmapped:NO];
        receiver->descriptor.storageMode = MTLStorageModeShared;
        receiver->descriptor.usage = MTLTextureUsageShaderWrite;
        if (!status && receiver->owned) receiver->destination = [receiver->device newTextureWithDescriptor:receiver->descriptor iosurface:CVPixelBufferGetIOSurface(receiver->owned) plane:0];
        receiver->descriptor.usage = MTLTextureUsageShaderRead;
        if (status || !receiver->queue || !receiver->destination) { fprintf(stderr, "Owned encoder input initialization failed: %d\n", status); return 1; }
    }
#endif
    FigScreenCaptureConfiguration *configuration = [NSClassFromString(@"FigScreenCaptureConfiguration") new];
    configuration.size = (CGSize){1620, 2160}; configuration.pixelFormat = receiver->sourceFormat;
    // Keep spare producer storage independent of downstream frame credits.
    configuration.imagePoolSize = 3; configuration.includePrivateContent = YES;
    configuration.minFrameInterval = CMTimeMake(1, (int32_t)fps); configuration.clientName = @"mios";
    FigScreenCaptureController *controller = [NSClassFromString(@"FigScreenCaptureController") screenCaptureControllerWithCaptureConfiguration:configuration];
    if (!configuration || !controller) { fprintf(stderr, "Native display capture initialization failed\n"); return 1; }
    controller.delegate = receiver;
    dispatch_source_t input = nil;
    dispatch_source_t inactivity = nil;
    dispatch_group_t inputClosed = nil;
    if (consumerACKs) {
        int descriptor = dup(STDIN_FILENO);
        int flags = descriptor < 0 ? -1 : fcntl(descriptor, F_GETFL);
        if (flags < 0 || fcntl(descriptor, F_SETFL, flags | O_NONBLOCK)) {
            if (descriptor >= 0) close(descriptor);
            perror("Consumer acknowledgement input"); return 1;
        }
        dispatch_queue_t inputQueue = dispatch_queue_create("mios.control", DISPATCH_QUEUE_SERIAL);
        input = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)descriptor, 0, inputQueue);
        inputClosed = dispatch_group_create();
        dispatch_group_enter(inputClosed);
        __weak dispatch_source_t weakInput = input;
        __block MIOSControlData incoming = {0};
        __block MIOSControlKind pending = MIOSReadCommand;
        __block size_t used = 0;
        __block uint64_t lastControl = nowNS();
        dispatch_source_set_event_handler(input, ^{
            for (;;) {
                size_t size = pending == MIOSReadMode ? sizeof incoming.mode : sizeof incoming.word;
                ssize_t bytes = read(descriptor, (uint8_t *)&incoming + used, size - used);
                if (bytes < 0 && errno == EINTR) continue;
                if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                uint64_t received = pending == MIOSReadClock ? nowNS() : 0;
                [receiver->condition lock];
                if (bytes <= 0) {
                    bool partial = used || pending != MIOSReadCommand;
                    bool incomplete = bytes < 0 || partial || (count ? receiver->acknowledged != count :
                        !receiver->stopping || (settings && settings->reconfigure));
                    if (incomplete) receiver->error = bytes < 0 ? errno : partial ? EPROTO : EPIPE;
                    [receiver->condition signal]; [receiver->condition unlock];
                    if (incomplete) cancelOutput();
                    dispatch_source_cancel(weakInput); return;
                }
                used += (size_t)bytes;
                if (used == size) {
                    uint64_t sequence = CFSwapInt64LittleToHost(incoming.word);
                    if (pending == MIOSReadMode) {
                        MIOSWireMode mode = {CFSwapInt64LittleToHost(incoming.mode.codec), CFSwapInt64LittleToHost(incoming.mode.height),
                            CFSwapInt64LittleToHost(incoming.mode.fps), CFSwapInt64LittleToHost(incoming.mode.bitrate)};
                        pending = MIOSReadCommand;
                        [receiver applyMode:mode];
                    }
                    else if (pending == MIOSReadBitrate) {
                        pending = MIOSReadCommand;
                        if (sequence < 100000 || sequence > 200000000) receiver->error = EPROTO;
                        else [receiver applyBitrate:(unsigned)sequence];
                    }
                    else if (pending == MIOSReadClock) {
                        pending = MIOSReadCommand;
                        dispatch_async(receiver->outputQueue, ^{
                            fprintf(stderr, "MIOS_CLOCK {\"client_ns\":%llu,\"receive_ns\":%llu,\"send_ns\":%llu}\n",
                                (unsigned long long)sequence, (unsigned long long)received, (unsigned long long)nowNS());
                        });
                    }
                    else if (sequence == MIOS_CONSUMER_BITRATE) pending = MIOSReadBitrate;
                    else if (sequence == MIOS_CONSUMER_MODE && settings) pending = MIOSReadMode;
                    else if (sequence == MIOS_CONSUMER_CLOCK) pending = MIOSReadClock;
                    else if (sequence == MIOS_CONSUMER_STOP && !count) {
                        receiver->stopping = true;
                        if (settings) settings->reconfigure = false;
                    }
                    else if (sequence == MIOS_CONSUMER_RESOURCES && !receiver->error) receiver->error = [receiver reportResources];
                    else if (sequence < receiver->sequenceBase || sequence - receiver->sequenceBase != receiver->acknowledged ||
                             sequence - receiver->sequenceBase >= receiver->submitted) receiver->error = EPROTO;
                    else {
#ifdef MIOS_DIAGNOSTICS
                        receiver->frames[(sequence - receiver->sequenceBase) % receiver->capacity].acknowledge_ns = nowNS();
#endif
                        ++receiver->acknowledged;
                        receiver->inFlight = receiver->submitted - MIN(receiver->completed, receiver->acknowledged);
                    }
                    used = 0;
                    if (!receiver->error && pending == MIOSReadCommand) lastControl = nowNS();
                    [receiver->condition signal];
                }
                bool failed = receiver->error != 0;
                [receiver->condition unlock];
                if (failed) { cancelOutput(); return; }
            }
        });
        dispatch_source_set_cancel_handler(input, ^{ close(descriptor); dispatch_group_leave(inputClosed); });
        if (settings) {
            inactivity = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, inputQueue);
            __weak dispatch_source_t weakInactivity = inactivity;
            dispatch_group_enter(inputClosed);
            dispatch_source_set_event_handler(inactivity, ^{
                uint64_t now = nowNS(), expires = lastControl + MIOS_CONTROL_TIMEOUT_NS;
                if (now < expires) {
                    dispatch_source_set_timer(weakInactivity, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(expires - now)), DISPATCH_TIME_FOREVER, 0);
                } else {
                    [receiver->condition lock];
                    if (!receiver->error) receiver->error = ETIMEDOUT;
                    [receiver->condition broadcast]; [receiver->condition unlock];
                    cancelOutput();
                }
            });
            dispatch_source_set_cancel_handler(inactivity, ^{ dispatch_group_leave(inputClosed); });
            dispatch_source_set_timer(inactivity, dispatch_time(DISPATCH_TIME_NOW, MIOS_CONTROL_TIMEOUT_NS), DISPATCH_TIME_FOREVER, 0);
            dispatch_resume(inactivity);
        }
        dispatch_resume(input);
    }
    uint64_t start = nowNS();
    if (settings) fprintf(stderr, "MIOS_MODE {\"sequence\":%llu,\"codec\":%u,\"width\":%u,\"height\":%u,\"fps\":%u,\"bitrate\":%u}\n",
        (unsigned long long)receiver->sequenceBase, receiver->codec, receiver->outputWidth, height, fps, bitrate);
    [controller startCapture];
    [receiver->condition lock];
    if (count) {
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:5 + count / 10.0];
        while ((receiver->submitting || (!receiver->error && (receiver->completed < count || (consumerACKs && receiver->acknowledged < count)))) && [receiver->condition waitUntilDate:deadline]) {}
        if (!receiver->error && (receiver->completed < count || receiver->submitting || (consumerACKs && receiver->acknowledged < count))) receiver->error = kCMSampleBufferError_DataFailed;
    } else while (receiver->submitting || (!receiver->error && !receiver->stopping)) [receiver->condition wait];
    [receiver->condition unlock];
    if (receiver->error) cancelOutput();
    controller.delegate = nil;
    [controller stopCapture];
    status = VTCompressionSessionCompleteFrames(receiver->session, kCMTimeInvalid);
    if (status) cancelOutput();
    dispatch_sync(receiver->outputQueue, ^{});
    [receiver->condition lock];
    bool changing = !status && !receiver->error && settings && settings->reconfigure;
    [receiver->condition unlock];
    if (changing) {
        MIOSWireFrame boundary = {.magic=MIOS_BOUNDARY_MAGIC, .sequence=receiver->sequenceBase + receiver->submitted};
        int exported = writeAll(&boundary, sizeof boundary);
        if (exported) {
            [receiver->condition lock];
            if (!receiver->error) receiver->error = exported;
            [receiver->condition unlock];
            cancelOutput();
        }
    }
    [receiver->condition lock];
    while (!status && !receiver->error && settings && settings->reconfigure && receiver->acknowledged < receiver->submitted)
        [receiver->condition wait];
    [receiver->condition unlock];
    if (input) {
        dispatch_source_cancel(input);
        if (inactivity) dispatch_source_cancel(inactivity);
        dispatch_group_wait(inputClosed, DISPATCH_TIME_FOREVER);
    }
    if (settings) settings->sequence = receiver->sequenceBase + receiver->submitted;
    uint64_t stopped = nowNS();
    if (status || receiver->error) {
        fprintf(stderr, "Encoder run failed: %d completed=%llu submitted=%llu acknowledged=%llu inflight=%u skipped=%llu\n",
            status ? status : receiver->error, (unsigned long long)receiver->completed, (unsigned long long)receiver->submitted,
            (unsigned long long)receiver->acknowledged, receiver->inFlight, (unsigned long long)receiver->skipped);
        return 1;
    }
    fprintf(stderr, "MIOS_ENCODE {\"frames\":%llu,\"capture_skipped_busy\":%llu,\"elapsed_ns\":%llu,\"copy_input\":%s,\"hardware_required\":true,\"hardware_reported\":%s,\"hardware_property_status\":%d,\"width\":%u,\"height\":%u,\"fps_requested\":%u,\"bitrate_requested\":%u,\"inflight_limit\":%u,\"low_latency_rate_control\":%s,\"capture_format\":%u,\"consumer_acks\":%s,\"acknowledged\":%llu,\"peak_inflight\":%u}\n",
        (unsigned long long)receiver->completed, (unsigned long long)receiver->skipped, (unsigned long long)(stopped - start), copyInput ? "true" : "false", hardwarePropertyStatus ? "null" : "true", hardwarePropertyStatus,
        receiver->outputWidth, height, fps, bitrate, limit, lowLatency ? "true" : "false", receiver->sourceFormat, consumerACKs ? "true" : "false", (unsigned long long)receiver->acknowledged, receiver->peakInFlight);
    fprintf(stderr, "Encoder format attachments: %s\n", receiver->formatAttachments.description.UTF8String);
#ifdef MIOS_DIAGNOSTICS
    for (unsigned i = 0; i < count; ++i) {
        MIOSEncodeFrame *frame = &receiver->frames[i];
        fprintf(stderr, "MIOS_ENCODE_FRAME {\"sequence\":%u,\"pts_ns\":%lld,\"arrival_ns\":%llu,\"encode_start_ns\":%llu,\"encode_end_ns\":%llu,\"submit_ns\":%llu,\"input_copy_ns\":%llu,\"export_ns\":%llu,\"bytes\":%u,\"keyframe\":%u,\"transform_flags\":%llu,\"source_id\":%u,\"acknowledge_ns\":%llu}\n", i,
            (long long)frame->wire.presentation_ns, (unsigned long long)frame->wire.arrival_ns, (unsigned long long)frame->wire.encode_start_ns,
            (unsigned long long)frame->wire.encode_end_ns, (unsigned long long)frame->submit_ns, (unsigned long long)frame->copy_ns,
            (unsigned long long)frame->export_ns, frame->wire.bytes, frame->wire.keyframe, (unsigned long long)frame->wire.transform_flags, frame->surfaceID, (unsigned long long)frame->acknowledge_ns);
    }
#endif
    return 0;
}
