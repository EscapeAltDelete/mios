#import "display.h"
#import "capture.h"
#import <VideoToolbox/VideoToolbox.h>
#import <mach/mach_time.h>
#import <dlfcn.h>
#import <errno.h>
#import <fcntl.h>
#import <unistd.h>
#import <sys/resource.h>
#import <mach/mach.h>
#import <sys/uio.h>

extern int writeAll(const void *, size_t);
extern int writeVectors(struct iovec *, int);
extern void cancelOutput(void);
#ifdef MIOS_CAPTURE_WAKE_TEST
#include <stdatomic.h>
extern void captureProbeSuspended(void);
extern void captureProbeResumed(void);
extern void captureProbeExported(uint64_t sequence, unsigned keyframe);
static atomic_bool captureProbeDropsCallbacks;
#endif
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);

typedef struct {
    MIOSWireFrame wire;
    CMSampleBufferRef source;
    CMSampleBufferRef encoded;
    bool finished, dropped;
} MIOSEncodeFrame;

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

enum { AccessUnitVectors = 32 };

static int appendAccessUnitVector(struct iovec *vectors, int *used, const void *bytes, size_t length) {
    if (*used == AccessUnitVectors) {
        int error = writeVectors(vectors, *used);
        if (error) return error;
        *used = 0;
    }
    vectors[(*used)++] = (struct iovec){(void *)bytes, length};
    return 0;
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
    struct iovec vectors[AccessUnitVectors] = {{wire, sizeof *wire}};
    int used = 1, error = 0;
    const uint8_t start[] = {0, 0, 0, 1};
    if (wire->keyframe) for (size_t i = 0; i < sets && !error; ++i) {
        if (parameterSet(format, i, &bytes, &length, NULL, NULL)) return EINVAL;
        error = appendAccessUnitVector(vectors, &used, start, sizeof start);
        if (!error) error = appendAccessUnitVector(vectors, &used, bytes, length);
    }
    size_t offset = 0, encodedLength = CMBlockBufferGetDataLength(data);
    while (!error && offset < encodedLength) {
        uint32_t nal;
        if (encodedLength - offset < 4 || CMBlockBufferCopyDataBytes(data, offset, 4, &nal)) return EINVAL;
        size_t remaining = CFSwapInt32BigToHost(nal);
        offset += 4;
        if (!remaining || remaining > encodedLength - offset) return EINVAL;
        bool first = true;
        while (!error && remaining) {
            size_t contiguous = 0;
            char *pointer = NULL;
            if (CMBlockBufferGetDataPointer(data, offset, &contiguous, NULL, &pointer) || !pointer || !contiguous) return EINVAL;
            size_t count = MIN(contiguous, remaining);
            if (first) error = appendAccessUnitVector(vectors, &used, start, sizeof start);
            if (!error) error = appendAccessUnitVector(vectors, &used, pointer, count);
            first = false;
            offset += count;
            remaining -= count;
        }
    }
    return error ? error : writeVectors(vectors, used);
}

@interface MIOSVideoEncoder : NSObject {
@public
    NSCondition *condition;
    dispatch_queue_t outputQueue;
    VTCompressionSessionRef session;
    MIOSEncodeFrame frames[2];
    unsigned outputWidth, outputHeight, visibleWidth, visibleHeight, inFlight, bitrate, expectedFPS;
    const MIOSNativeDisplay *display;
    uint64_t submitted, completed, acknowledged, sequenceBase, callbacks, skippedCredits, skippedSubmitting, encoderDropped;
    MIOSCaptureSettings *settings;
    CMVideoCodecType codec;
    OSType sourceFormat;
    bool submitting, stopping, forceKeyframe, refreshRequested;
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
    for (unsigned i = 0; i < 2; ++i) {
        if (frames[i].source) CFRelease(frames[i].source);
        if (frames[i].encoded) CFRelease(frames[i].encoded);
    }
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)sample transformFlags:(uint64_t)flags {
    (void)controller;
    @autoreleasepool {
#ifdef MIOS_CAPTURE_WAKE_TEST
        if (atomic_load(&captureProbeDropsCallbacks)) return;
#endif
        uint64_t arrival = nowNS();
        [condition lock];
        if (error || stopping) { [condition unlock]; return; }
        ++callbacks;
        CVPixelBufferRef image = sample ? CMSampleBufferGetImageBuffer(sample) : NULL;
        CMTime pts = sample ? CMSampleBufferGetPresentationTimeStamp(sample) : kCMTimeInvalid;
        IOSurfaceRef surface = image ? CVPixelBufferGetIOSurface(image) : NULL;
        if (!surface || !CMSampleBufferDataIsReady(sample) || !CMTIME_IS_NUMERIC(pts) || pts.epoch ||
            CVPixelBufferGetWidth(image) < 2 || CVPixelBufferGetHeight(image) < 2 ||
            CVPixelBufferGetPixelFormatType(image) != sourceFormat || IOSurfaceGetPixelFormat(surface) != sourceFormat) {
            error = kCMSampleBufferError_InvalidMediaFormat;
            fprintf(stderr, "Unexpected encoder source: %zux%zu cv=0x%08x surface=0x%08x ready=%d pts_flags=%u epoch=%lld\n",
                image ? CVPixelBufferGetWidth(image) : 0, image ? CVPixelBufferGetHeight(image) : 0,
                image ? CVPixelBufferGetPixelFormatType(image) : 0, surface ? IOSurfaceGetPixelFormat(surface) : 0,
                sample ? CMSampleBufferDataIsReady(sample) : 0, pts.flags, (long long)pts.epoch);
            [condition signal]; [condition unlock]; return;
        }
        if (inFlight == 2 || submitting) {
            if (inFlight == 2) ++skippedCredits; else ++skippedSubmitting;
            [condition unlock]; return;
        }
        int64_t timestamp = CMTimeConvertScale(pts, 1000000000, kCMTimeRoundingMethod_Default).value;
        if (submitted && timestamp <= frames[(submitted - 1) % 2].wire.presentation_ns) {
            error = kCMSampleBufferError_InvalidMediaFormat;
            [condition signal]; [condition unlock]; return;
        }
        MIOSEncodeFrame *frame = &frames[submitted++ % 2];
        *frame = (MIOSEncodeFrame){0};
        frame->source = (CMSampleBufferRef)CFRetain(sample);
        frame->wire = (MIOSWireFrame){.magic=MIOS_FRAME_MAGIC, .sequence=sequenceBase + submitted - 1, .presentation_ns=timestamp,
            .arrival_ns=arrival, .codec=codec, .width=(uint16_t)outputWidth, .height=(uint16_t)outputHeight,
            .visible_width=(uint16_t)visibleWidth, .visible_height=(uint16_t)visibleHeight, .nominal_fps=expectedFPS, .transform_flags=flags};
        ++inFlight;
        submitting = true;
        bool keyframeRequested = forceKeyframe;
    forceKeyframe = refreshRequested = false;
        [condition unlock];
        OSStatus colorStatus = noErr;
        CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
        CFTypeRef primaries = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_ColorPrimaries) : NULL;
        CFTypeRef transfer = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_TransferFunction) : NULL;
        CFTypeRef matrix = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_YCbCrMatrix) : NULL;
        if (!primaries || !transfer || !matrix || !CFEqual(primaries, kCVImageBufferColorPrimaries_ITU_R_709_2) ||
            !CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2) ||
            (!CFEqual(transfer, kCVImageBufferTransferFunction_sRGB) && !CFEqual(transfer, kCVImageBufferTransferFunction_ITU_R_709_2))) {
            fprintf(stderr, "Unsupported display source colour metadata\n");
            colorStatus = kCMSampleBufferError_InvalidMediaFormat;
        } else {
            frame->wire.color_primaries = 1;
            frame->wire.transfer_function = CFEqual(transfer, kCVImageBufferTransferFunction_sRGB) ? 13 : 1;
            frame->wire.ycbcr_matrix = 1;
            if (frame->wire.sequence == sequenceBase) {
                colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_ColorPrimaries, primaries);
                if (!colorStatus) colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_TransferFunction, transfer);
                if (!colorStatus) colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_YCbCrMatrix, matrix);
            } else if (frame->wire.transfer_function != frames[(submitted - 2) % 2].wire.transfer_function) {
                fprintf(stderr, "Display transfer function changed inside the encoded stream\n");
                colorStatus = kCMSampleBufferError_InvalidMediaFormat;
            }
        }
        frame->wire.encode_start_ns = nowNS();
        VTEncodeInfoFlags information = 0;
        NSDictionary *properties = keyframeRequested ? @{(__bridge id)kVTEncodeFrameOptionKey_ForceKeyFrame:@YES} : nil;
        OSStatus status = colorStatus ? colorStatus : VTCompressionSessionEncodeFrame(session, image, pts, kCMTimeInvalid, (__bridge CFDictionaryRef)properties, frame, &information);
        uint64_t returned = settings->diagnostics ? nowNS() : 0;
        [condition lock];
        submitting = false;
        if (settings->diagnostics) fprintf(stderr, "MIOS_SUBMIT {\"sequence\":%llu,\"return_ns\":%llu}\n",
            (unsigned long long)frame->wire.sequence, (unsigned long long)returned);
        if (status || (information & kVTEncodeInfo_FrameDropped)) {
            if ((information & kVTEncodeInfo_FrameDropped) && !frame->dropped) { frame->dropped = true; ++encoderDropped; }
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
            if ((flags & kVTEncodeInfo_FrameDropped) && !frame->dropped) { frame->dropped = true; ++encoderDropped; }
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
        if (error || completed == submitted || !frames[completed % 2].encoded) { [condition unlock]; return; }
        MIOSEncodeFrame *frame = &frames[completed % 2];
        CMSampleBufferRef sample = frame->encoded;
        frame->encoded = NULL;
        [condition unlock];
        uint64_t exportBegin = settings->diagnostics ? nowNS() : 0;
        int exportError = exportAccessUnit(sample, &frame->wire);
        uint64_t exportEnd = exportBegin ? nowNS() : 0;
        CFRelease(sample);
        [condition lock];
        if (exportError) {
            if (!error) error = exportError;
            fprintf(stderr, "Access-unit export failed: %d\n", exportError);
        } else ++completed;
        uint64_t exportedSequence = frame->wire.sequence;
        uint32_t exportedBytes = frame->wire.bytes;
#ifdef MIOS_CAPTURE_WAKE_TEST
        unsigned exportedKeyframe = frame->wire.keyframe;
#endif
        frame->finished = true;
        inFlight = submitted - MIN(completed, acknowledged);
        [condition signal];
        [condition unlock];
#ifdef MIOS_CAPTURE_WAKE_TEST
        if (!exportError) captureProbeExported(exportedSequence, exportedKeyframe);
#endif
        if (exportBegin) fprintf(stderr, "MIOS_EXPORT {\"sequence\":%llu,\"begin_ns\":%llu,\"end_ns\":%llu,\"bytes\":%u}\n",
            (unsigned long long)exportedSequence,
            (unsigned long long)exportBegin, (unsigned long long)exportEnd, exportedBytes);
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
    fprintf(stderr, "MIOS_RESOURCES {\"native_ns\":%llu,\"footprint_bytes\":%llu,\"user_cpu_ns\":%llu,\"system_cpu_ns\":%llu,\"submitted\":%llu,\"completed\":%llu,\"acknowledged\":%llu,\"capture_skipped_busy\":%llu,\"inflight\":%u,\"capture_callbacks\":%llu,\"skipped_credits\":%llu,\"skipped_submitting\":%llu,\"encoder_dropped\":%llu}\n",
        (unsigned long long)nowNS(), (unsigned long long)memory.phys_footprint,
        (unsigned long long)usage.ru_utime.tv_sec * 1000000000 + (unsigned long long)usage.ru_utime.tv_usec * 1000,
        (unsigned long long)usage.ru_stime.tv_sec * 1000000000 + (unsigned long long)usage.ru_stime.tv_usec * 1000,
        (unsigned long long)submitted, (unsigned long long)completed, (unsigned long long)acknowledged,
        (unsigned long long)(skippedCredits + skippedSubmitting), inFlight,
        (unsigned long long)callbacks, (unsigned long long)skippedCredits, (unsigned long long)skippedSubmitting, (unsigned long long)encoderDropped);
    return 0;
}
// Control methods hold condition, releasing it only while a VT API call is active.
- (void)applyBitrate:(unsigned)value {
    if (error) return;
    if (stopping) {
        if (settings->reconfigure) settings->bitrate = value;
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
    settings->bitrate = bitrate;
    unsigned applied = bitrate;
    dispatch_async(outputQueue, ^{ fprintf(stderr, "MIOS_BITRATE {\"bitrate\":%u}\n", applied); });
}
- (void)applyMode:(MIOSWireMode)mode {
    if (error) return;
    if ((stopping && !settings->reconfigure) || !MIOSModeIsValid(mode) || mode.height > display->height || mode.fps > display->maximumFPS) { error = EPROTO; return; }
    if (!stopping && mode.codec == codec && mode.height == visibleHeight && mode.fps == expectedFPS) {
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

int captureSession(MIOSCaptureSettings *settings) {
    unsigned height = settings->height, fps = settings->fps, bitrate = settings->bitrate;
    bool hevc = settings->hevc, lowLatency = !hevc;
    const MIOSNativeDisplay *display = nativeDisplay();
    if (!display) return 1;
    if (height > display->height || fps > display->maximumFPS) {
        fprintf(stderr, "Requested mode exceeds native display capabilities\n"); return 1;
    }
    MIOSVideoEncoder *receiver = [MIOSVideoEncoder new];
    receiver->bitrate = bitrate;
    receiver->expectedFPS = fps;
    receiver->settings = settings;
    receiver->sequenceBase = settings->sequence;
    receiver->display = display;
    receiver->visibleWidth = MIOSScaledWidth(display->width, display->height, height);
    receiver->visibleHeight = height;
    if (receiver->visibleWidth < 2) { fprintf(stderr, "Requested output width is too small\n"); return 1; }
    receiver->outputWidth = MIOSCodedDimension(receiver->visibleWidth);
    receiver->outputHeight = MIOSCodedDimension(height);
    receiver->codec = hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264;
    receiver->sourceFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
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
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}, (__bridge NSString *)kCVPixelBufferMetalCompatibilityKey:@YES};
    OSStatus status = VTCompressionSessionCreate(kCFAllocatorDefault, (int32_t)receiver->outputWidth, (int32_t)receiver->outputHeight,
        receiver->codec, (__bridge CFDictionaryRef)specification, (__bridge CFDictionaryRef)attributes, NULL, encoded, (__bridge void *)receiver, &receiver->session);
    if (status) { fprintf(stderr, "Native hardware encoder creation: %d\n", status); return 1; }
    NSMutableDictionary *properties = [@{(__bridge NSString *)kVTCompressionPropertyKey_RealTime:@YES,
        (__bridge NSString *)kVTCompressionPropertyKey_AllowFrameReordering:@NO,
        (__bridge NSString *)kVTCompressionPropertyKey_ExpectedFrameRate:@(fps),
        (__bridge NSString *)kVTCompressionPropertyKey_MaxKeyFrameInterval:@(fps),
        (__bridge NSString *)kVTCompressionPropertyKey_AverageBitRate:@(bitrate),
        (__bridge NSString *)kVTCompressionPropertyKey_ProfileLevel:(__bridge NSString *)(hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel)} mutableCopy];
    NSDictionary *transfer = encoderTransferProperties(receiver->visibleWidth, receiver->visibleHeight);
    if (transfer) properties[(__bridge NSString *)kVTCompressionPropertyKey_PixelTransferProperties] = transfer;
    status = VTSessionSetProperties(receiver->session, (__bridge CFDictionaryRef)properties);
    if (!status) status = VTCompressionSessionPrepareToEncodeFrames(receiver->session);
    if (status) { fprintf(stderr, "Native hardware encoder configuration: %d\n", status); return 1; }
    CFTypeRef hardware = NULL;
    status = VTSessionCopyProperty(receiver->session, *usingHardware, kCFAllocatorDefault, &hardware);
    bool accelerated = !status && hardware && CFEqual(hardware, kCFBooleanTrue);
    if (hardware) CFRelease(hardware);
    if ((!status && !accelerated) || (status && (!lowLatency || status != kVTPropertyNotSupportedErr))) { fprintf(stderr, "Required hardware encoding was not established: %d\n", status); return 1; }
    if (status) fprintf(stderr, "MIOS_INFO Hardware was required at creation; the low-latency encoder's hardware-status query returned %d\n", status);
    FigScreenCaptureConfiguration *configuration = [NSClassFromString(@"FigScreenCaptureConfiguration") new];
    configuration.size = (CGSize){display->width, display->height}; configuration.pixelFormat = receiver->sourceFormat;
    // Keep spare producer storage independent of downstream frame credits.
    configuration.imagePoolSize = 3; configuration.includePrivateContent = YES;
    configuration.minFrameInterval = CMTimeMake(1, (int32_t)fps); configuration.clientName = @"mios";
    FigScreenCaptureController *controller = [NSClassFromString(@"FigScreenCaptureController") screenCaptureControllerWithCaptureConfiguration:configuration];
    if (!configuration || !controller) { fprintf(stderr, "Native display capture initialization failed\n"); return 1; }
    controller.delegate = receiver;
    dispatch_source_t input = nil;
    dispatch_source_t inactivity = nil;
    dispatch_group_t inputClosed = nil;
    {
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
        MIOSControlState *control = &settings->control;
        __block uint64_t lastControl = nowNS();
        dispatch_source_set_event_handler(input, ^{
            for (;;) {
                size_t size = control->pending == MIOSReadMode ? sizeof control->incoming.mode : sizeof control->incoming.word;
                ssize_t bytes = read(descriptor, (uint8_t *)&control->incoming + control->used, size - control->used);
                if (bytes < 0 && errno == EINTR) continue;
                if (bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
                uint64_t received = control->pending == MIOSReadClock ? nowNS() : 0;
                [receiver->condition lock];
                if (bytes <= 0) {
                    bool partial = control->used || control->pending != MIOSReadCommand;
                    bool incomplete = bytes < 0 || partial || (!receiver->stopping || settings->reconfigure);
                    if (incomplete) receiver->error = bytes < 0 ? errno : partial ? EPROTO : EPIPE;
                    [receiver->condition signal]; [receiver->condition unlock];
                    if (incomplete) cancelOutput();
                    dispatch_source_cancel(weakInput); return;
                }
                control->used += (size_t)bytes;
                if (control->used == size) {
                    uint64_t sequence = CFSwapInt64LittleToHost(control->incoming.word);
                    if (control->pending == MIOSReadMode) {
                        MIOSWireMode mode = {CFSwapInt64LittleToHost(control->incoming.mode.codec), CFSwapInt64LittleToHost(control->incoming.mode.height),
                            CFSwapInt64LittleToHost(control->incoming.mode.fps), CFSwapInt64LittleToHost(control->incoming.mode.bitrate)};
                        control->pending = MIOSReadCommand;
                        [receiver applyMode:mode];
                    }
                    else if (control->pending == MIOSReadBitrate) {
                        control->pending = MIOSReadCommand;
                        if (!sequence || sequence > UINT32_MAX) receiver->error = EPROTO;
                        else [receiver applyBitrate:(unsigned)sequence];
                    }
                    else if (control->pending == MIOSReadClock) {
                        control->pending = MIOSReadCommand;
                        dispatch_async(receiver->outputQueue, ^{
                            fprintf(stderr, "MIOS_CLOCK {\"client_ns\":%llu,\"receive_ns\":%llu,\"send_ns\":%llu}\n",
                                (unsigned long long)sequence, (unsigned long long)received, (unsigned long long)nowNS());
                        });
                    }
                    else if (sequence == MIOS_CONSUMER_BITRATE) control->pending = MIOSReadBitrate;
                    else if (sequence == MIOS_CONSUMER_MODE) control->pending = MIOSReadMode;
                    else if (sequence == MIOS_CONSUMER_CLOCK) control->pending = MIOSReadClock;
                    else if (sequence == MIOS_CONSUMER_DIAGNOSTICS) settings->diagnostics = true;
                    else if (sequence == MIOS_CONSUMER_KEYFRAME) {
                        if (!receiver->forceKeyframe) {
                            uint64_t submitted = receiver->submitted;
                            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC / fps), inputQueue, ^{
                                [receiver->condition lock];
                                if (!receiver->error && !receiver->stopping && receiver->forceKeyframe && receiver->submitted == submitted) {
                                    receiver->refreshRequested = true;
                                    [receiver->condition signal];
                                }
                                [receiver->condition unlock];
                            });
                        }
                        receiver->forceKeyframe = true;
                    }
                    else if (sequence == MIOS_CONSUMER_STOP) {
                        receiver->stopping = true;
                        settings->reconfigure = false;
                    }
                    else if (sequence == MIOS_CONSUMER_RESOURCES && !receiver->error) receiver->error = [receiver reportResources];
                    else if (sequence < receiver->sequenceBase || sequence - receiver->sequenceBase != receiver->acknowledged ||
                             sequence - receiver->sequenceBase >= receiver->submitted) receiver->error = EPROTO;
                    else {
                        if (settings->diagnostics) fprintf(stderr, "MIOS_ACK {\"sequence\":%llu,\"native_ns\":%llu,\"inflight\":%u}\n",
                            (unsigned long long)sequence, (unsigned long long)nowNS(), receiver->inFlight);
                        ++receiver->acknowledged;
                        receiver->inFlight = receiver->submitted - MIN(receiver->completed, receiver->acknowledged);
                    }
                    control->used = 0;
                    if (!receiver->error && control->pending == MIOSReadCommand) lastControl = nowNS();
                    [receiver->condition signal];
                }
                bool failed = receiver->error != 0;
                [receiver->condition unlock];
                if (failed) { cancelOutput(); return; }
            }
        });
        dispatch_source_set_cancel_handler(input, ^{ close(descriptor); dispatch_group_leave(inputClosed); });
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
        dispatch_resume(input);
    }
    fprintf(stderr, "MIOS_MODE {\"sequence\":%llu,\"codec\":%u,\"width\":%u,\"height\":%u,\"fps\":%u,\"bitrate\":%u}\n",
        (unsigned long long)receiver->sequenceBase, receiver->codec, receiver->outputWidth, receiver->outputHeight, fps, bitrate);
    [controller startCapture];
#ifdef MIOS_CAPTURE_WAKE_TEST
    bool probePaused = false;
#endif
    [receiver->condition lock];
    while (receiver->submitting || (!receiver->error && !receiver->stopping)) {
#ifdef MIOS_CAPTURE_WAKE_TEST
        if (!probePaused && receiver->completed && !receiver->inFlight && !receiver->submitting && !receiver->error && !receiver->stopping) {
            probePaused = true;
            atomic_store(&captureProbeDropsCallbacks, true);
            captureProbeSuspended();
        }
#endif
        if (!receiver->error && !receiver->stopping && !receiver->submitting && !receiver->inFlight &&
            receiver->refreshRequested && receiver->forceKeyframe) {
            receiver->refreshRequested = false;
            receiver->submitting = true;
            [receiver->condition unlock];
            FigScreenCaptureController *fresh = [NSClassFromString(@"FigScreenCaptureController") screenCaptureControllerWithCaptureConfiguration:configuration];
            if (fresh) {
                controller.delegate = nil;
                [controller stopCapture];
                controller = fresh;
            } else fprintf(stderr, "Native display recovery could not create a capture controller\n");
            [receiver->condition lock];
            receiver->submitting = false;
            [receiver->condition broadcast];
            if (!fresh || receiver->error || receiver->stopping) continue;
            [receiver->condition unlock];
#ifdef MIOS_CAPTURE_WAKE_TEST
            atomic_store(&captureProbeDropsCallbacks, false);
            captureProbeResumed();
#endif
            controller.delegate = receiver;
            [controller startCapture];
            [receiver->condition lock];
        } else [receiver->condition wait];
    }
    [receiver->condition unlock];
    if (receiver->error) cancelOutput();
    controller.delegate = nil;
    [controller stopCapture];
    status = VTCompressionSessionCompleteFrames(receiver->session, kCMTimeInvalid);
    if (status) cancelOutput();
    dispatch_sync(receiver->outputQueue, ^{});
    [receiver->condition lock];
    bool changing = !status && !receiver->error && settings->reconfigure;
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
    while (!status && !receiver->error && settings->reconfigure && receiver->acknowledged < receiver->submitted)
        [receiver->condition wait];
    [receiver->condition unlock];
    if (input) {
        dispatch_source_cancel(input);
        if (inactivity) dispatch_source_cancel(inactivity);
        dispatch_group_wait(inputClosed, DISPATCH_TIME_FOREVER);
    }
    settings->sequence = receiver->sequenceBase + receiver->submitted;
    if (status || receiver->error) {
        fprintf(stderr, "Encoder run failed: %d completed=%llu submitted=%llu acknowledged=%llu inflight=%u skipped=%llu\n",
            status ? status : receiver->error, (unsigned long long)receiver->completed, (unsigned long long)receiver->submitted,
            (unsigned long long)receiver->acknowledged, receiver->inFlight,
            (unsigned long long)(receiver->skippedCredits + receiver->skippedSubmitting));
        return 1;
    }
    return 0;
}
