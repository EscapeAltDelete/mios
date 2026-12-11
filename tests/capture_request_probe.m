#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdlib.h>
#include <time.h>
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
@end

static void selectors(Class type) {
    for (Class c = type; c && c != [NSObject class]; c = class_getSuperclass(c)) {
        unsigned count = 0;
        Method *methods = class_copyMethodList(c, &count);
        for (unsigned i = 0; i < count; ++i) printf("%s\n", sel_getName(method_getName(methods[i])));
        free(methods);
    }
}

int main(void) {
    @autoreleasepool {
        const MIOSNativeDisplay *display = nativeDisplay();
        Class controllerClass = NSClassFromString(@"FigScreenCaptureController");
        Class configurationClass = NSClassFromString(@"FigScreenCaptureConfiguration");
        if (!display || !controllerClass || !configurationClass) return 1;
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
        CMTime previous = kCMTimeInvalid;
        for (unsigned attempt = 0; attempt < 4; ++attempt) {
            if (attempt == 2) controller = [controllerClass screenCaptureControllerWithCaptureConfiguration:configuration];
            if (!controller) return 1;
            CaptureRequestProbe *probe = [CaptureRequestProbe new];
            controller.delegate = probe;
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            [controller startCapture];
            BOOL received = [probe waitForFrame];
            uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
            controller.delegate = nil;
            [controller stopCapture];
            CMTime pts = [probe pts];
            BOOL monotonic = CMTIME_IS_NUMERIC(pts) && (!CMTIME_IS_NUMERIC(previous) || CMTimeCompare(pts, previous) > 0);
            printf("attempt=%u received=%d elapsed_ns=%llu increasing_pts=%d\n", attempt, received,
                (unsigned long long)elapsed, monotonic);
            if (received) previous = pts;
        }
        return 0;
    }
}
