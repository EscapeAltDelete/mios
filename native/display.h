#import <Foundation/Foundation.h>
#import <CoreMedia/CoreMedia.h>
#import <CoreVideo/CoreVideo.h>

// Private signatures verified on the target, including CMTime passed by value.
@interface FigScreenCaptureConfiguration : NSObject
@property(nonatomic) CGSize size;
@property(nonatomic) uint32_t pixelFormat;
@property(nonatomic) int64_t imagePoolSize;
@property(nonatomic) BOOL includePrivateContent;
@property(nonatomic) CMTime minFrameInterval;
@property(nonatomic, copy) NSString *clientName;
@end

@interface FigScreenCaptureController : NSObject
+ (instancetype)screenCaptureControllerWithCaptureConfiguration:(FigScreenCaptureConfiguration *)configuration;
@property(nonatomic, weak) id delegate;
- (void)startCapture;
- (void)stopCapture;
- (void)suspendCapture;
- (void)resumeCapture;
@end
