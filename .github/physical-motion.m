#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <AVFoundation/AVFoundation.h>
#import <notify.h>

static const char *inputEvent = "com.escapealtdelete.mios.physical-input";

@interface MIOSMotionView : UIView
@property(nonatomic) CGFloat elapsed;
@end

@implementation MIOSMotionView
- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
    (void)touches; (void)event;
    int token;
    uint64_t count=0;
    if (notify_register_check(inputEvent,&token)==NOTIFY_STATUS_OK) {
        if (notify_get_state(token,&count)==NOTIFY_STATUS_OK) notify_set_state(token,count+1);
        notify_cancel(token);
    }
    notify_post(inputEvent);
}
- (void)drawRect:(CGRect)dirty {
    (void)dirty;
    CGFloat w=self.bounds.size.width, h=self.bounds.size.height;
    CGFloat step=self.elapsed*12;
    for (unsigned y=0;y<32;++y) for (unsigned x=0;x<24;++x) {
        CGFloat hue=(CGFloat)((x*13+y*17+(unsigned)(step*8)*(x+y+1))%64)/64;
        CGFloat value=.55+.35*sin(step+x*.3+y*.23);
        [[UIColor colorWithHue:hue saturation:.85 brightness:value alpha:1] setFill];
        UIRectFill(CGRectMake(floor(w*x/24),floor(h*y/32),ceil(w/24),ceil(h/32)));
    }
    [[UIColor whiteColor] setFill];
    UIRectFill(CGRectMake((w-44)*(.5+.48*sin(self.elapsed*4)),h*.45,44,h*.12));
}
@end

@interface MIOSMotionApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@property(nonatomic,strong) MIOSMotionView *pattern;
@property(nonatomic,strong) CADisplayLink *clock;
@property(nonatomic,strong) AVAudioEngine *audio;
@property(nonatomic,strong) AVAudioSourceNode *tone;
@end

@implementation MIOSMotionApp
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    (void)application; (void)options;
    self.window=[[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *screen=[UIViewController new];
    self.pattern=[[MIOSMotionView alloc] initWithFrame:self.window.bounds];
    screen.view=self.pattern;
    self.window.rootViewController=screen;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)application {
    (void)application;
    self.clock=[CADisplayLink displayLinkWithTarget:self selector:@selector(draw:)];
    [self.clock addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    [AVAudioSession.sharedInstance setCategory:AVAudioSessionCategoryAmbient error:NULL];
    self.audio=[AVAudioEngine new];
    AVAudioFormat *format=[[AVAudioFormat alloc] initStandardFormatWithSampleRate:48000 channels:2];
    __block double phase=0;
    self.tone=[[AVAudioSourceNode alloc] initWithFormat:format renderBlock:^OSStatus(BOOL *silence,
        const AudioTimeStamp *time, AVAudioFrameCount count, AudioBufferList *output) {
        (void)time;
        *silence=NO;
        for (AVAudioFrameCount i=0;i<count;++i) {
            float sample=(float)(0.0001*sin(phase));
            phase+=2*M_PI*440/48000;
            if (phase>=2*M_PI) phase-=2*M_PI;
            for (unsigned channel=0;channel<output->mNumberBuffers;++channel)
                ((float *)output->mBuffers[channel].mData)[i]=sample;
        }
        return noErr;
    }];
    [self.audio attachNode:self.tone];
    [self.audio connect:self.tone to:self.audio.mainMixerNode format:format];
    [self.audio startAndReturnError:NULL];
}
- (void)applicationWillResignActive:(UIApplication *)application {
    (void)application;
    [self.clock invalidate];
    self.clock=nil;
    [self.audio stop];
    self.audio=nil;
    self.tone=nil;
}
- (void)draw:(CADisplayLink *)clock {
    self.pattern.elapsed+=clock.targetTimestamp-clock.timestamp;
    [self.pattern setNeedsDisplay];
}
@end

int main(int argc,char **argv) {
    @autoreleasepool {
        if (argc==2 && !strcmp(argv[1],"--physical-count")) {
            int token;
            uint64_t count=0;
            if (notify_register_check(inputEvent,&token)!=NOTIFY_STATUS_OK) return 1;
            uint32_t status=notify_get_state(token,&count);
            notify_cancel(token);
            printf("%llu\n",(unsigned long long)count);
            return status!=NOTIFY_STATUS_OK;
        }
        return UIApplicationMain(argc,argv,nil,NSStringFromClass(MIOSMotionApp.class));
    }
}
