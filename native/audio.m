#import <Foundation/Foundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <dlfcn.h>
#import <mach/mach_time.h>
#import <stdatomic.h>
#import <limits.h>
#import <math.h>
#import <unistd.h>
#import <sys/uio.h>
#import "../common/protocol.h"

@interface AVAudioFormat : NSObject
- (instancetype)initWithCommonFormat:(NSUInteger)format sampleRate:(double)rate channels:(uint32_t)channels interleaved:(BOOL)interleaved;
- (const AudioStreamBasicDescription *)streamDescription;
@end
@interface ATAudioTapDescription : NSObject
- (instancetype)initSystemTapWithFormat:(AVAudioFormat *)format;
@end
@interface ATAudioTap : NSObject
- (instancetype)initWithTapDescription:(ATAudioTapDescription *)description;
@end

extern int writeAll(const void *, size_t);
extern int writeVectors(struct iovec *, int);
extern void cancelOutput(void);

enum { AudioFrames = 512, AudioSlots = 8 };
typedef struct {
    MIOSWireAudioBlock wire;
    float samples[AudioFrames * 2];
} AudioBlock;

typedef struct {
    AudioBlock blocks[AudioSlots];
    atomic_uint head, tail;
    unsigned slots;
    atomic_int outcome;
    atomic_bool overflow;
    atomic_bool notified;
    atomic_bool startRequested;
    uint64_t sequence;
    atomic_uint_fast64_t dropped;
    mach_timebase_info_data_t timebase;
    dispatch_semaphore_t ready;
    __typeof__(&AudioQueueEnqueueBuffer) enqueue;
} AudioCapture;

static void publishAudio(AudioCapture *capture, unsigned head) {
    atomic_store_explicit(&capture->head, head, memory_order_release);
    if (!atomic_exchange_explicit(&capture->notified, true, memory_order_acq_rel))
        dispatch_semaphore_signal(capture->ready);
}

static void waitForAudio(AudioCapture *capture) {
    dispatch_semaphore_wait(capture->ready, DISPATCH_TIME_FOREVER);
    // Acquire publications coalesced into the wake before checking the ring again.
    atomic_exchange_explicit(&capture->notified, false, memory_order_acq_rel);
}

static void finishAudio(AudioCapture *capture, int error) {
    int running = INT_MAX;
    if (atomic_compare_exchange_strong_explicit(&capture->outcome, &running, error, memory_order_acq_rel, memory_order_relaxed)) {
        if (error) cancelOutput();
        dispatch_semaphore_signal(capture->ready);
    }
}

static void audioReceived(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer,
                          const AudioTimeStamp *time, UInt32 packets, const AudioStreamPacketDescription *descriptions) {
    (void)packets; (void)descriptions;
    AudioCapture *capture = context;
    if (atomic_load_explicit(&capture->outcome, memory_order_acquire) != INT_MAX) return;
    unsigned bytes = buffer->mAudioDataByteSize;
    if (!bytes || bytes > sizeof capture->blocks[0].samples || bytes % 8 ||
        (time->mFlags & (kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid)) !=
        (kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid) ||
        !isfinite(time->mSampleTime) || time->mSampleTime < 0 || time->mSampleTime >= (double)UINT64_MAX) {
        finishAudio(capture, EPROTO); return;
    }
    unsigned head = atomic_load_explicit(&capture->head, memory_order_relaxed);
    unsigned tail = atomic_load_explicit(&capture->tail, memory_order_acquire);
    uint64_t sequence = capture->sequence++;
    if (head - tail == capture->slots) {
        atomic_fetch_add_explicit(&capture->dropped, bytes / 8, memory_order_relaxed);
        atomic_store_explicit(&capture->overflow, true, memory_order_release);
    } else {
        AudioBlock *block = &capture->blocks[head % capture->slots];
        block->wire = (MIOSWireAudioBlock){MIOS_AUDIO_BLOCK_MAGIC, bytes, sequence,
            (uint64_t)((__uint128_t)time->mHostTime * capture->timebase.numer / capture->timebase.denom),
            (uint64_t)time->mSampleTime};
        memcpy(block->samples, buffer->mAudioData, bytes);
        publishAudio(capture, head + 1);
    }
    OSStatus status = capture->enqueue(queue, buffer, 0, NULL);
    if (status) finishAudio(capture, status);
}

int serveAudio(unsigned frames) {
    void *library = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_NOW | RTLD_GLOBAL);
    void *audio = dlopen("/System/Library/Frameworks/AVFAudio.framework/AVFAudio", RTLD_NOW | RTLD_GLOBAL);
    if (!library || !audio) { fprintf(stderr, "Load native audio frameworks failed\n"); return 1; }
    __typeof__(&AudioQueueNewInput) create = dlsym(library, "AudioQueueNewInput");
    __typeof__(&AudioQueueSetProperty) property = dlsym(library, "AudioQueueSetProperty");
    __typeof__(&AudioQueueAllocateBuffer) allocate = dlsym(library, "AudioQueueAllocateBuffer");
    __typeof__(&AudioQueueEnqueueBuffer) enqueue = dlsym(library, "AudioQueueEnqueueBuffer");
    __typeof__(&AudioQueueStart) start = dlsym(library, "AudioQueueStart");
    __typeof__(&AudioQueueStop) stop = dlsym(library, "AudioQueueStop");
    __typeof__(&AudioQueueDispose) dispose = dlsym(library, "AudioQueueDispose");
    if (!create || !property || !allocate || !enqueue || !start || !stop || !dispose) {
        fprintf(stderr, "Required native audio functions are unavailable\n"); return 1;
    }
    AVAudioFormat *format = [[NSClassFromString(@"AVAudioFormat") alloc] initWithCommonFormat:1 sampleRate:48000 channels:2 interleaved:YES];
    ATAudioTapDescription *description = [[NSClassFromString(@"ATAudioTapDescription") alloc] initSystemTapWithFormat:format];
    ATAudioTap *tap = [[NSClassFromString(@"ATAudioTap") alloc] initWithTapDescription:description];
    if (!format || !description || !tap) { fprintf(stderr, "System audio tap is unavailable\n"); return 1; }
    AudioCapture *capture = calloc(1, sizeof(*capture));
    if (!capture) { perror("Allocate audio capture"); return 1; }
    capture->slots = (4 * AudioFrames) / frames;
    atomic_init(&capture->outcome, INT_MAX);
    atomic_init(&capture->head, 0); atomic_init(&capture->tail, 0); atomic_init(&capture->dropped, 0);
    atomic_init(&capture->overflow, false); atomic_init(&capture->notified, false);
    atomic_init(&capture->startRequested, false);
    capture->ready = dispatch_semaphore_create(0); capture->enqueue = enqueue;
    mach_timebase_info(&capture->timebase);
    AudioQueueRef queue = NULL;
    OSStatus result = create(format.streamDescription, audioReceived, capture, NULL, NULL, 0x800, &queue);
    // Processing-only input; install the system tap before any queue can start. No microphone session is activated.
    if (!result) result = property(queue, 'qtob', (__bridge void *)tap, sizeof(void *));
    for (unsigned i = 0; !result && i < 3; ++i) {
        AudioQueueBufferRef buffer = NULL;
        result = allocate(queue, frames * 8, &buffer);
        if (!result) result = enqueue(queue, buffer, 0, NULL);
    }
    dispatch_queue_t control = dispatch_queue_create("mios.audio.control", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t stopped = dispatch_semaphore_create(0);
    dispatch_source_t startDeadline = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, control);
    dispatch_source_set_timer(startDeadline, dispatch_time(DISPATCH_TIME_NOW, MIOS_CONTROL_TIMEOUT_NS), DISPATCH_TIME_FOREVER, 0);
    dispatch_source_set_event_handler(startDeadline, ^{ finishAudio(capture, ETIMEDOUT); });
    dispatch_source_set_cancel_handler(startDeadline, ^{ dispatch_semaphore_signal(stopped); });
    dispatch_resume(startDeadline);
    __block struct { uint64_t words[2]; size_t used; } command = {0};
    dispatch_source_t input = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, STDIN_FILENO, 0, control);
    dispatch_source_set_event_handler(input, ^{
        size_t required = command.used < sizeof(uint64_t) ? sizeof(uint64_t) : sizeof command.words;
        ssize_t count = read(STDIN_FILENO, (uint8_t *)command.words + command.used, required - command.used);
        if (!count) { finishAudio(capture, command.used ? EPROTO : 0); return; }
        if (count < 0) { if (errno != EINTR && errno != EAGAIN) finishAudio(capture, errno); return; }
        command.used += (size_t)count;
        if (command.used < sizeof(uint64_t)) return;
        if (command.words[0] == MIOS_AUDIO_START && command.used == sizeof(uint64_t)) {
            if (atomic_exchange_explicit(&capture->startRequested, true, memory_order_acq_rel)) { finishAudio(capture, EPROTO); return; }
            dispatch_source_cancel(startDeadline);
            command.used = 0; dispatch_semaphore_signal(capture->ready);
        } else if (command.words[0] == MIOS_CONSUMER_CLOCK) {
            if (command.used < sizeof command.words) return;
            uint64_t received = (uint64_t)((__uint128_t)mach_absolute_time() * capture->timebase.numer / capture->timebase.denom);
            uint64_t sent = (uint64_t)((__uint128_t)mach_absolute_time() * capture->timebase.numer / capture->timebase.denom);
            fprintf(stderr, "MIOS_CLOCK {\"client_ns\":%llu,\"receive_ns\":%llu,\"send_ns\":%llu}\n",
                (unsigned long long)command.words[1], (unsigned long long)received, (unsigned long long)sent);
            command.used = 0;
        } else finishAudio(capture, EPROTO);
    });
    dispatch_source_set_cancel_handler(input, ^{ dispatch_semaphore_signal(stopped); });
    dispatch_resume(input);
    MIOSWireAudioFormat wire = {MIOS_AUDIO_MAGIC, 48000, 2, 32, frames, 1};
    if (!result) result = writeAll(&wire, sizeof wire);
    bool started = false;
    while (!result && atomic_load_explicit(&capture->outcome, memory_order_acquire) == INT_MAX &&
           !atomic_load_explicit(&capture->startRequested, memory_order_acquire))
        waitForAudio(capture);
    if (!result && atomic_load_explicit(&capture->outcome, memory_order_acquire) == INT_MAX) {
        result = start(queue, NULL); started = result == 0;
    }
    if (result) finishAudio(capture, result);
    while (atomic_load_explicit(&capture->outcome, memory_order_acquire) == INT_MAX) {
        unsigned tail = atomic_load_explicit(&capture->tail, memory_order_relaxed);
        unsigned head = atomic_load_explicit(&capture->head, memory_order_acquire);
        if (atomic_exchange_explicit(&capture->overflow, false, memory_order_acq_rel)) {
            // Discard queued history after an overrun. The next sequence/sample-position gap exposes the discontinuity.
            uint64_t discarded = 0;
            for (unsigned position = tail; position != head; ++position) discarded += capture->blocks[position % capture->slots].wire.bytes / 8;
            atomic_fetch_add_explicit(&capture->dropped, discarded, memory_order_relaxed);
            atomic_store_explicit(&capture->tail, head, memory_order_release);
            continue;
        }
        if (head == tail) { waitForAudio(capture); continue; }
        AudioBlock *block = &capture->blocks[tail % capture->slots];
        struct iovec vectors[] = {{&block->wire, sizeof block->wire}, {block->samples, block->wire.bytes}};
        result = writeVectors(vectors, 2);
        if (result) { finishAudio(capture, result); break; }
        atomic_store_explicit(&capture->tail, tail + 1, memory_order_release);
    }
    dispatch_source_cancel(input);
    dispatch_source_cancel(startDeadline);
    dispatch_semaphore_wait(stopped, DISPATCH_TIME_FOREVER);
    dispatch_semaphore_wait(stopped, DISPATCH_TIME_FOREVER);
    OSStatus stopStatus = started ? stop(queue, true) : 0;
    OSStatus disposeStatus = queue ? dispose(queue, true) : 0;
    if (!result) result = atomic_load_explicit(&capture->outcome, memory_order_acquire);
    if (!result) result = stopStatus ? stopStatus : disposeStatus;
    fprintf(stderr, "MIOS_AUDIO {\"callbacks\":%llu,\"dropped_frames\":%llu,\"status\":%d}\n",
        (unsigned long long)capture->sequence, (unsigned long long)atomic_load_explicit(&capture->dropped, memory_order_relaxed), result);
    capture->ready = nil; free(capture);
    return result ? 1 : 0;
}
