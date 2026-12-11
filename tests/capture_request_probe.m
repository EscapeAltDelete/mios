#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#import "../native/capture.h"
#import "../native/display.h"

@interface CaptureRequestProbe : NSObject {
    dispatch_semaphore_t firstFrame;
    NSLock *lock;
    unsigned frames;
    CMTime firstPTS;
}
- (void)reset;
- (BOOL)waitForFrame;
- (CMTime)pts;
- (unsigned)frameCount;
@end

@implementation CaptureRequestProbe
- (instancetype)init {
    self = [super init];
    if (self) {
        lock = [NSLock new];
        [self reset];
    }
    return self;
}
- (void)reset {
    [lock lock];
    firstFrame = dispatch_semaphore_create(0);
    frames = 0;
    firstPTS = kCMTimeInvalid;
    [lock unlock];
}
- (void)screenCaptureController:(id)controller didReceiveSampleBuffer:(CMSampleBufferRef)sample transformFlags:(uint64_t)flags {
    (void)controller; (void)flags;
    [lock lock];
    if (!frames++) {
        firstPTS = CMSampleBufferGetPresentationTimeStamp(sample);
        dispatch_semaphore_signal(firstFrame);
    }
    [lock unlock];
}
- (BOOL)waitForFrame {
    return dispatch_semaphore_wait(firstFrame, dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC)) == 0;
}
- (CMTime)pts {
    [lock lock];
    CMTime value = firstPTS;
    [lock unlock];
    return value;
}
- (unsigned)frameCount {
    [lock lock];
    unsigned value = frames;
    [lock unlock];
    return value;
}
@end

@interface FigScreenCaptureController (CaptureRequestProbe)
- (void)suspendCapture;
- (void)resumeCapture;
@end

static int controlFD;
static _Atomic(uint64_t) requestedAt;
static _Atomic(unsigned) resumes;
static atomic_bool recovered;

static void control(uint64_t value) {
    if (write(controlFD, &value, sizeof value) != (ssize_t)sizeof value) abort();
}

void captureProbeSuspended(void) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 150 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        atomic_store(&requestedAt, clock_gettime_nsec_np(CLOCK_UPTIME_RAW));
        control(MIOS_CONSUMER_KEYFRAME);
    });
}

void captureProbeResumed(void) { atomic_fetch_add(&resumes, 1); }

void captureProbeExported(uint64_t sequence, unsigned keyframe) {
    control(sequence);
    uint64_t requested = atomic_load(&requestedAt);
    if (keyframe && requested && atomic_load(&resumes) && !atomic_exchange(&recovered, true)) {
        fprintf(stderr, "recovery_received=1 resumes=%u elapsed_ns=%llu\n", atomic_load(&resumes),
            (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - requested));
        control(MIOS_CONSUMER_STOP);
    }
}

static void selectors(Class type) {
    for (Class c = type; c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned count = 0;
        Method *methods = class_copyMethodList(c, &count);
        for (unsigned i = 0; i < count; ++i) printf("%s\n", sel_getName(method_getName(methods[i])));
        free(methods);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const MIOSNativeDisplay *display = nativeDisplay();
        Class controllerClass = NSClassFromString(@"FigScreenCaptureController");
        Class configurationClass = NSClassFromString(@"FigScreenCaptureConfiguration");
        if (!display || !controllerClass || !configurationClass) return 1;
        if (argc == 2 && !strcmp(argv[1], "--worker")) {
            int descriptors[2];
            if (pipe(descriptors) || dup2(descriptors[0], STDIN_FILENO) < 0) return 1;
            close(descriptors[0]); controlFD = descriptors[1];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 4 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                if (!atomic_load(&recovered)) control(MIOS_CONSUMER_STOP);
            });
            MIOSCaptureSettings settings = {.height=display->height, .fps=display->maximumFPS, .bitrate=10000000};
            int status = captureSession(&settings);
            close(controlFD);
            return status || !atomic_load(&recovered);
        }
        puts("Controller selectors"); selectors(controllerClass);
        puts("Configuration selectors"); selectors(configurationClass);
        FigScreenCaptureConfiguration *configuration = [configurationClass new];
        configuration.size = (CGSize){display->width, display->height};
        configuration.pixelFormat = kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        configuration.imagePoolSize = 3; configuration.includePrivateContent = YES;
        configuration.minFrameInterval = CMTimeMake(1, (int32_t)display->maximumFPS);
        configuration.clientName = @"mios";
        FigScreenCaptureController *controller = [controllerClass screenCaptureControllerWithCaptureConfiguration:configuration];
        if (!controller) return 1;
        Method suspend = class_getInstanceMethod(controllerClass, @selector(suspendCapture));
        Method resume = class_getInstanceMethod(controllerClass, @selector(resumeCapture));
        char suspendReturn[8] = {}, resumeReturn[8] = {};
        if (!suspend || !resume || method_getNumberOfArguments(suspend) != 2 || method_getNumberOfArguments(resume) != 2) return 1;
        method_getReturnType(suspend, suspendReturn, sizeof suspendReturn);
        method_getReturnType(resume, resumeReturn, sizeof resumeReturn);
        if (suspendReturn[0] != 'v' || resumeReturn[0] != 'v') return 1;
        CaptureRequestProbe *probe = [CaptureRequestProbe new];
        controller.delegate = probe;
        [controller startCapture];
        if (![probe waitForFrame]) { controller.delegate = nil; [controller stopCapture]; return 1; }
        CMTime previous = [probe pts];
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            [controller suspendCapture];
            [NSThread sleepForTimeInterval:.06];
            unsigned before = [probe frameCount];
            [NSThread sleepForTimeInterval:.20];
            unsigned idle = [probe frameCount] - before;
            [probe reset];
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [controller resumeCapture];
            BOOL received = [probe waitForFrame];
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            CMTime pts = [probe pts];
            BOOL monotonic = CMTIME_IS_NUMERIC(pts) && (!CMTIME_IS_NUMERIC(previous) || CMTimeCompare(pts, previous) > 0);
            printf("attempt=%u received=%d elapsed_ns=%llu increasing_pts=%d idle_callbacks=%u\n", attempt, received,
                (unsigned long long)elapsed, monotonic, idle);
            if (received) previous = pts;
        }
        controller.delegate = nil;
        [controller stopCapture];
        return 0;
    }
}
