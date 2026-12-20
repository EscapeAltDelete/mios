#import "display.h"
#import "capture.h"
#import "pyrowave.h"
#import <mach/mach_time.h>
#import <errno.h>
#import <fcntl.h>
#import <unistd.h>
#import <sys/resource.h>
#import <mach/mach.h>
#import <sys/uio.h>
#import <string.h>

extern int writeAll(const void *, size_t);
extern int writeVectors(struct iovec *, int);
extern void cancelOutput(void);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);

static const OSType sourceFormat = MIOS_SOURCE_FORMAT;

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
    const void *notSync = attachment ? CFDictionaryGetValue(attachment, kCMSampleAttachmentKey_NotSync) : NULL;
    wire->keyframe = !notSync || notSync == kCFBooleanFalse;
    const size_t encodedLength = CMBlockBufferGetDataLength(data);
    size_t sets = 0, length = 0, total = encodedLength;
    const uint8_t *bytes = NULL;
    int headerLength = 0;
    if (parameterSet(format, 0, &bytes, &length, &sets, &headerLength) || headerLength != 4) return EINVAL;
    if (wire->keyframe) for (size_t i = 0; i < sets; ++i) {
        if ((i && parameterSet(format, i, &bytes, &length, NULL, NULL)) || length > MIOS_MAX_ACCESS_UNIT) return EINVAL;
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
    size_t offset = 0;
    size_t contiguous = 0;
    char *pointer = NULL;
    while (!error && offset < encodedLength) {
        uint32_t nal;
        if (encodedLength - offset < sizeof nal) return EINVAL;
        if (!contiguous && (CMBlockBufferGetDataPointer(data, offset, &contiguous, NULL, &pointer) || !pointer || !contiguous)) return EINVAL;
        if (contiguous >= sizeof nal) {
            memcpy(&nal, pointer, sizeof nal);
            pointer += sizeof nal;
            contiguous -= sizeof nal;
        } else {
            if (CMBlockBufferCopyDataBytes(data, offset, sizeof nal, &nal)) return EINVAL;
            contiguous = 0;
        }
        size_t remaining = CFSwapInt32BigToHost(nal);
        offset += sizeof nal;
        if (!remaining || remaining > encodedLength - offset) return EINVAL;
        error = appendAccessUnitVector(vectors, &used, start, sizeof start);
        while (!error && remaining) {
            if (!contiguous && (CMBlockBufferGetDataPointer(data, offset, &contiguous, NULL, &pointer) || !pointer || !contiguous)) return EINVAL;
            size_t count = MIN(contiguous, remaining);
            error = appendAccessUnitVector(vectors, &used, pointer, count);
            pointer += count;
            contiguous -= count;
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
    EmberwaveContext *gpu;
    EmberwaveEncoder *pyro;
    CVMetalTextureCacheRef textureCache;
    NSMutableData *compressed[2];
    size_t budget;
    MIOSEncodeFrame frames[2];
    unsigned outputWidth, outputHeight, visibleWidth, visibleHeight, inFlight, expectedFPS;
    const MIOSNativeDisplay *display;
    uint64_t submitted, completed, acknowledged, sequenceBase, callbacks, skippedCredits, skippedSubmitting, encoderDropped;
    MIOSCaptureSettings *settings;
    CMVideoCodecType codec;
    bool submitting, stopping, forceKeyframe, exporting;
    int32_t error;
}
- (void)output:(CMSampleBufferRef)sample status:(OSStatus)status flags:(VTEncodeInfoFlags)flags submission:(uint64_t)index;
- (void)acknowledge:(uint64_t)sequence;
- (void)drainOutput;
- (void)reportResources;
- (void)applyBitrate:(unsigned)value;
- (void)applyMode:(MIOSWireMode)mode;
@end

static void encoded(void *reference, void *source, OSStatus status, VTEncodeInfoFlags flags, CMSampleBufferRef sample) {
    @autoreleasepool { [(__bridge MIOSVideoEncoder *)reference output:sample status:status flags:flags submission:(uintptr_t)source]; }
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
    if (textureCache) CFRelease(textureCache);
    if (pyro) emberwave_encoder_destroy(pyro);
    if (gpu) emberwave_context_destroy(gpu);
    if (session) { VTCompressionSessionInvalidate(session); CFRelease(session); }
    for (unsigned i = 0; i < 2; ++i) {
        if (frames[i].source) CFRelease(frames[i].source);
        if (frames[i].encoded) CFRelease(frames[i].encoded);
    }
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)sample transformFlags:(uint64_t)flags {
    (void)controller;
    @autoreleasepool {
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
            [condition signal]; [condition unlock];
            fprintf(stderr, "Unexpected encoder source: %zux%zu cv=0x%08x surface=0x%08x ready=%d pts_flags=%u epoch=%lld\n",
                image ? CVPixelBufferGetWidth(image) : 0, image ? CVPixelBufferGetHeight(image) : 0,
                image ? CVPixelBufferGetPixelFormatType(image) : 0, surface ? IOSurfaceGetPixelFormat(surface) : 0,
                sample ? CMSampleBufferDataIsReady(sample) : 0, pts.flags, (long long)pts.epoch);
            return;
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
        forceKeyframe = false;
        [condition unlock];
        OSStatus colorStatus = noErr;
        CMFormatDescriptionRef description = CMSampleBufferGetFormatDescription(sample);
        CFTypeRef primaries = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_ColorPrimaries) : NULL;
        CFTypeRef transfer = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_TransferFunction) : NULL;
        CFTypeRef matrix = description ? CMFormatDescriptionGetExtension(description, kCMFormatDescriptionExtension_YCbCrMatrix) : NULL;
        bool srgb = transfer && CFEqual(transfer, kCVImageBufferTransferFunction_sRGB);
        if (!primaries || !transfer || !matrix || !CFEqual(primaries, kCVImageBufferColorPrimaries_ITU_R_709_2) ||
            !CFEqual(matrix, kCVImageBufferYCbCrMatrix_ITU_R_709_2) ||
            (!srgb && !CFEqual(transfer, kCVImageBufferTransferFunction_ITU_R_709_2))) {
            fprintf(stderr, "Unsupported display source colour metadata\n");
            colorStatus = kCMSampleBufferError_InvalidMediaFormat;
        } else {
            frame->wire.color_primaries = 1;
            frame->wire.transfer_function = srgb ? 13 : 1;
            frame->wire.ycbcr_matrix = 1;
            if (session && frame->wire.sequence == sequenceBase) {
                colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_ColorPrimaries, primaries);
                if (!colorStatus) colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_TransferFunction, transfer);
                if (!colorStatus) colorStatus = VTSessionSetProperty(session, kVTCompressionPropertyKey_YCbCrMatrix, matrix);
            } else if (submitted > 1 && frame->wire.transfer_function != frames[(submitted - 2) % 2].wire.transfer_function) {
                fprintf(stderr, "Display transfer function changed inside the encoded stream\n");
                colorStatus = kCMSampleBufferError_InvalidMediaFormat;
            }
        }
        frame->wire.encode_start_ns = nowNS();
        VTEncodeInfoFlags information = 0;
        NSDictionary *properties = keyframeRequested ? @{(__bridge id)kVTEncodeFrameOptionKey_ForceKeyFrame:@YES} : nil;
        uint64_t submission = submitted;
        OSStatus status = colorStatus;
        if (!status && pyro) {
            NSMutableData *buffer = compressed[(submission - 1) % 2];
            if (buffer.length < budget) buffer.length = budget;
            status = pyroEncode(pyro, textureCache, image, buffer.mutableBytes, budget, &frame->wire);
            if (!status) [self output:NULL status:noErr flags:0 submission:submission];
        } else if (!status) {
            status = VTCompressionSessionEncodeFrame(session, image, pts, kCMTimeInvalid, (__bridge CFDictionaryRef)properties, (void *)(uintptr_t)submission, &information);
        }
        uint64_t returned = settings->diagnostics ? nowNS() : 0;
        if (!status && (information & kVTEncodeInfo_FrameDropped))
            [self output:NULL status:noErr flags:information submission:submission];
        [condition lock];
        submitting = false;
        if (status) {
            error = status;
            if (frame->source) { CFRelease(frame->source); frame->source = NULL; }
            if (!frame->finished) { frame->finished = true; --inFlight; }
        }
        [condition broadcast];
        [condition unlock];
        if (returned) fprintf(stderr, "MIOS_SUBMIT {\"submission\":%llu,\"return_ns\":%llu}\n",
            (unsigned long long)submission, (unsigned long long)returned);
    }
}
- (void)output:(CMSampleBufferRef)sample status:(OSStatus)status flags:(VTEncodeInfoFlags)flags submission:(uint64_t)index {
    uint64_t end = nowNS();
    [condition lock];
    // Both the return flags and the callback can report a synchronous drop.
    if (index <= completed + encoderDropped || index > submitted) { [condition unlock]; return; }
    MIOSEncodeFrame *frame = &frames[(index - 1) % 2];
    if (frame->finished) { [condition unlock]; return; }
    frame->finished = true;
    frame->wire.encode_end_ns = end;
    CMSampleBufferRef source = frame->source;
    frame->source = NULL;
    if (!status && (flags & kVTEncodeInfo_FrameDropped)) {
        frame->dropped = true;
        forceKeyframe = true;
    } else if (status || (!sample && !pyro)) {
        error = status ? status : kCMSampleBufferError_DataFailed;
        --inFlight;
        [condition signal];
    } else if (sample) frame->encoded = (CMSampleBufferRef)CFRetain(sample);
    bool ready = !error;
    [condition unlock];
    if (source) CFRelease(source);
    if (ready) dispatch_async(outputQueue, ^{ @autoreleasepool { [self drainOutput]; } });
}
- (void)drainOutput {
    for (;;) {
        [condition lock];
        uint64_t retired = completed + encoderDropped;
        if (error || retired == submitted) { [condition unlock]; return; }
        MIOSEncodeFrame *frame = &frames[retired % 2];
        if (frame->dropped) {
            ++encoderDropped;
            --inFlight;
            [condition unlock];
            continue;
        }
        if (!frame->finished) { [condition unlock]; return; }
        // Only exported samples occupy wire sequence numbers and require ACKs.
        frame->wire.sequence = sequenceBase + completed;
        exporting = true;
        CMSampleBufferRef sample = frame->encoded;
        frame->encoded = NULL;
        [condition unlock];
        uint64_t exportBegin = settings->diagnostics ? nowNS() : 0;
        int exportError;
        if (pyro) {
            struct iovec vectors[] = {{&frame->wire, sizeof frame->wire}, {compressed[retired % 2].mutableBytes, frame->wire.bytes}};
            exportError = writeVectors(vectors, 2);
        } else exportError = exportAccessUnit(sample, &frame->wire);
        uint64_t exportEnd = exportBegin ? nowNS() : 0;
        if (sample) CFRelease(sample);
        [condition lock];
        exporting = false;
        if (exportError) {
            if (!error) error = exportError;
        } else ++completed;
        uint64_t exportedSequence = frame->wire.sequence;
        uint32_t exportedBytes = frame->wire.bytes;
        inFlight = submitted - encoderDropped - MIN(completed, acknowledged);
        [condition signal];
        [condition unlock];
        if (exportError) fprintf(stderr, "Access-unit export failed: %d\n", exportError);
        if (exportBegin) fprintf(stderr, "MIOS_EXPORT {\"sequence\":%llu,\"begin_ns\":%llu,\"end_ns\":%llu,\"bytes\":%u}\n",
            (unsigned long long)exportedSequence,
            (unsigned long long)exportBegin, (unsigned long long)exportEnd, exportedBytes);
        if (exportError) return;
    }
}
- (void)acknowledge:(uint64_t)sequence {
    // The consumer may reply before writev returns to drainOutput.
    if (sequence != sequenceBase + acknowledged || acknowledged >= completed + exporting) {
        error = EPROTO;
        return;
    }
    ++acknowledged;
    inFlight = submitted - encoderDropped - MIN(completed, acknowledged);
}
- (void)screenCaptureController:(id)controller didFailWithStatus:(int32_t)status {
    (void)controller;
    [condition lock]; error = status ? status : kCMSampleBufferError_DataFailed; [condition signal]; [condition unlock];
}
// Called with condition held; snapshot all counters before releasing it.
- (void)reportResources {
    uint64_t sampledAt = nowNS(), sent = submitted, exported = completed, acked = acknowledged;
    uint64_t delivered = callbacks, noCredits = skippedCredits, busy = skippedSubmitting, dropped = encoderDropped;
    unsigned pending = inFlight;
    [condition unlock];
    task_vm_info_data_t memory;
    mach_msg_type_number_t size = TASK_VM_INFO_COUNT;
    kern_return_t status = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&memory, &size);
    struct rusage usage;
    if (!status && getrusage(RUSAGE_SELF, &usage)) status = errno;
    if (!status) fprintf(stderr, "MIOS_RESOURCES {\"native_ns\":%llu,\"footprint_bytes\":%llu,\"user_cpu_ns\":%llu,\"system_cpu_ns\":%llu,\"submitted\":%llu,\"completed\":%llu,\"acknowledged\":%llu,\"capture_skipped_busy\":%llu,\"inflight\":%u,\"capture_callbacks\":%llu,\"skipped_credits\":%llu,\"skipped_submitting\":%llu,\"encoder_dropped\":%llu}\n",
        (unsigned long long)sampledAt, (unsigned long long)memory.phys_footprint,
        (unsigned long long)usage.ru_utime.tv_sec * 1000000000 + (unsigned long long)usage.ru_utime.tv_usec * 1000,
        (unsigned long long)usage.ru_stime.tv_sec * 1000000000 + (unsigned long long)usage.ru_stime.tv_usec * 1000,
        (unsigned long long)sent, (unsigned long long)exported, (unsigned long long)acked,
        (unsigned long long)(noCredits + busy), pending,
        (unsigned long long)delivered, (unsigned long long)noCredits, (unsigned long long)busy, (unsigned long long)dropped);
    [condition lock];
    if (status && !error) error = status;
}
// Control methods hold condition, releasing it only while a VT API call is active.
- (void)applyBitrate:(unsigned)value {
    if (value != settings->bitrate) {
        while (submitting && !error) [condition wait];
        if (error) return;
        submitting = true;
        [condition unlock];
        NSNumber *number = @(value);
        OSStatus changed = 0;
        if (pyro) {
            budget = pyroBudget(value, expectedFPS);
            if (!budget) changed = EINVAL;
        } else changed = VTSessionSetProperty(session, kVTCompressionPropertyKey_AverageBitRate, (__bridge CFNumberRef)number);
        [condition lock];
        submitting = false;
        if (changed && !error) error = changed;
        if (!changed) settings->bitrate = value;
        [condition broadcast];
        if (changed) return;
    }
    dispatch_async(outputQueue, ^{ fprintf(stderr, "MIOS_BITRATE {\"bitrate\":%u}\n", value); });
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
    settings->codec = (unsigned)mode.codec;
    settings->reconfigure = true;
    stopping = true;
}
- (void)screenCaptureControllerDidReceiveClearScreen:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled]; }
- (void)screenCaptureControllerMediaServicesWereReset:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataFailed]; }
- (void)screenCaptureControllerWasPreempted:(id)controller { [self screenCaptureController:controller didFailWithStatus:kCMSampleBufferError_DataCanceled]; }
@end

int captureSession(MIOSCaptureSettings *settings) {
    unsigned height = settings->height, fps = settings->fps, bitrate = settings->bitrate;
    const MIOSNativeDisplay *display = nativeDisplay();
    if (!display) return 1;
    if (height > display->height || fps > display->maximumFPS) {
        fprintf(stderr, "Requested mode exceeds native display capabilities\n"); return 1;
    }
    MIOSVideoEncoder *receiver = [MIOSVideoEncoder new];
    receiver->expectedFPS = fps;
    receiver->settings = settings;
    receiver->sequenceBase = settings->sequence;
    receiver->display = display;
    receiver->visibleWidth = MIOSScaledWidth(display->width, display->height, height);
    receiver->visibleHeight = height;
    if (receiver->visibleWidth < 2) { fprintf(stderr, "Requested output width is too small\n"); return 1; }
    receiver->outputWidth = MIOSCodedDimension(receiver->visibleWidth);
    receiver->outputHeight = MIOSCodedDimension(height);
    receiver->codec = settings->codec;
    const MIOSWireMode mode = {receiver->codec, height, fps, bitrate};
    if (mode.codec == MIOS_CODEC_PYROWAVE) {
        receiver->gpu = pyroContext();
        receiver->pyro = pyroEncoder(receiver->gpu, receiver->visibleWidth, height);
        receiver->budget = pyroBudget(bitrate, fps);
        if (!receiver->pyro || !receiver->budget) return 1;
        id<MTLDevice> device = (__bridge id<MTLDevice>)emberwave_context_metal_device(receiver->gpu);
        NSDictionary *usage = @{(__bridge NSString *)kCVMetalTextureUsage:@(MTLTextureUsageShaderRead)};
        if (CVMetalTextureCacheCreate(NULL, NULL, device, (__bridge CFDictionaryRef)usage, &receiver->textureCache)) return 1;
        for (unsigned i = 0; i < 2; ++i) receiver->compressed[i] = [NSMutableData dataWithLength:receiver->budget];
    } else if (!createHardwareEncoder(receiver->visibleWidth, height, mode, encoded, (__bridge void *)receiver, &receiver->session)) return 1;
    FigScreenCaptureConfiguration *configuration = [NSClassFromString(@"FigScreenCaptureConfiguration") new];
    configuration.size = receiver->visibleWidth == receiver->outputWidth && height == receiver->outputHeight ?
        (CGSize){receiver->visibleWidth, height} : (CGSize){display->width, display->height};
    configuration.pixelFormat = sourceFormat;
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
                uint64_t sequence = 0, ackTime = 0;
                unsigned ackInFlight = 0;
                if (control->used == size) {
                    sequence = CFSwapInt64LittleToHost(control->incoming.word);
                    if (control->pending == MIOSReadMode) {
                        MIOSWireMode mode = {CFSwapInt64LittleToHost(control->incoming.mode.codec), CFSwapInt64LittleToHost(control->incoming.mode.height),
                            CFSwapInt64LittleToHost(control->incoming.mode.fps), CFSwapInt64LittleToHost(control->incoming.mode.bitrate)};
                        control->pending = MIOSReadCommand;
                        [receiver applyMode:mode];
                    }
                    else if (control->pending == MIOSReadClock) {
                        control->pending = MIOSReadCommand;
                        dispatch_async(receiver->outputQueue, ^{
                            fprintf(stderr, "MIOS_CLOCK {\"client_ns\":%llu,\"receive_ns\":%llu,\"send_ns\":%llu}\n",
                                (unsigned long long)sequence, (unsigned long long)received, (unsigned long long)nowNS());
                        });
                    }
                    else if (sequence == MIOS_CONSUMER_MODE) control->pending = MIOSReadMode;
                    else if (sequence == MIOS_CONSUMER_CLOCK) control->pending = MIOSReadClock;
                    else if (sequence == MIOS_CONSUMER_DIAGNOSTICS) settings->diagnostics = true;
                    else if (sequence == MIOS_CONSUMER_KEYFRAME) receiver->forceKeyframe = true;
                    else if (sequence == MIOS_CONSUMER_STOP) {
                        receiver->stopping = true;
                        settings->reconfigure = false;
                    }
                    else if (sequence == MIOS_CONSUMER_RESOURCES) { if (!receiver->error) [receiver reportResources]; }
                    else {
                        if (settings->diagnostics) { ackTime = nowNS(); ackInFlight = receiver->inFlight; }
                        [receiver acknowledge:sequence];
                    }
                    control->used = 0;
                    if (!receiver->error && control->pending == MIOSReadCommand) lastControl = nowNS();
                    [receiver->condition signal];
                }
                bool failed = receiver->error != 0;
                [receiver->condition unlock];
                if (ackTime) fprintf(stderr, "MIOS_ACK {\"sequence\":%llu,\"native_ns\":%llu,\"inflight\":%u}\n",
                    (unsigned long long)sequence, (unsigned long long)ackTime, ackInFlight);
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
    [receiver->condition lock];
    while (receiver->submitting || (!receiver->error && !receiver->stopping)) [receiver->condition wait];
    bool failed = receiver->error != 0;
    [receiver->condition unlock];
    if (failed) cancelOutput();
    controller.delegate = nil;
    [controller stopCapture];
    OSStatus status = receiver->session ? VTCompressionSessionCompleteFrames(receiver->session, kCMTimeInvalid) : noErr;
    if (status) cancelOutput();
    dispatch_sync(receiver->outputQueue, ^{});
    [receiver->condition lock];
    bool changing = !status && !receiver->error && settings->reconfigure;
    [receiver->condition unlock];
    if (changing) {
        MIOSWireFrame boundary = {.magic=MIOS_BOUNDARY_MAGIC, .sequence=receiver->sequenceBase + receiver->completed};
        int exported = writeAll(&boundary, sizeof boundary);
        if (exported) {
            [receiver->condition lock];
            if (!receiver->error) receiver->error = exported;
            [receiver->condition unlock];
            cancelOutput();
        }
    }
    [receiver->condition lock];
    while (!status && !receiver->error && settings->reconfigure && receiver->acknowledged < receiver->completed)
        [receiver->condition wait];
    [receiver->condition unlock];
    dispatch_source_cancel(input);
    dispatch_source_cancel(inactivity);
    dispatch_group_wait(inputClosed, DISPATCH_TIME_FOREVER);
    settings->sequence = receiver->sequenceBase + receiver->completed;
    if (status || receiver->error) {
        fprintf(stderr, "Encoder run failed: %d completed=%llu submitted=%llu acknowledged=%llu inflight=%u skipped=%llu\n",
            status ? status : receiver->error, (unsigned long long)receiver->completed, (unsigned long long)receiver->submitted,
            (unsigned long long)receiver->acknowledged, receiver->inFlight,
            (unsigned long long)(receiver->skippedCredits + receiver->skippedSubmitting));
        return 1;
    }
    return 0;
}
