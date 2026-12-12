#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>

@interface MIOSMotionView : UIView
@property(nonatomic) CGFloat elapsed;
@property(nonatomic) BOOL checker;
@end

@implementation MIOSMotionView
- (void)drawRect:(CGRect)dirty {
    (void)dirty;
    CGFloat w=self.bounds.size.width, h=self.bounds.size.height;
    if (self.checker) {
        for (unsigned r=0;r<4;++r) for (unsigned c=0;c<4;++c) {
            [((r+c)&1 ? UIColor.whiteColor : UIColor.blackColor) setFill];
            UIRectFill(CGRectMake(floor(w*c/4),floor(h*r/4),ceil(w/4),ceil(h/4)));
        }
        return;
    }
    CGFloat step=self.elapsed*5;
    for (unsigned y=0;y<16;++y) for (unsigned x=0;x<12;++x) {
        CGFloat hue=(CGFloat)((x*13+y*17)%64)/64;
        CGFloat value=.55+.35*sin(step+x*.3+y*.23);
        [[UIColor colorWithHue:hue saturation:.85 brightness:value alpha:1] setFill];
        UIRectFill(CGRectMake(floor(w*x/12),floor(h*y/16),ceil(w/12),ceil(h/16)));
    }
    [[UIColor whiteColor] setFill];
    UIRectFill(CGRectMake((w-44)*(.5+.48*sin(self.elapsed*4)),h*.45,44,h*.12));
}
@end

@interface MIOSMotionApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@property(nonatomic,strong) MIOSMotionView *pattern;
@property(nonatomic,strong) CADisplayLink *clock;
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
}
- (void)applicationWillResignActive:(UIApplication *)application {
    (void)application;
    [self.clock invalidate];
    self.clock=nil;
}
- (BOOL)application:(UIApplication *)application openURL:(NSURL *)url options:(NSDictionary *)options {
    (void)application; (void)options;
    self.pattern.checker=[url.host isEqualToString:@"fidelity"];
    [self.pattern setNeedsDisplay];
    return YES;
}
- (void)draw:(CADisplayLink *)clock {
    self.pattern.elapsed+=clock.targetTimestamp-clock.timestamp;
    [self.pattern setNeedsDisplay];
}
@end

int main(int argc,char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MIOSMotionApp.class)); }
}
