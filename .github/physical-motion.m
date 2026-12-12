#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>

@interface MIOSMotionView : UIView
@property(nonatomic) CGFloat elapsed;
@end

@implementation MIOSMotionView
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
- (void)draw:(CADisplayLink *)clock {
    self.pattern.elapsed+=clock.targetTimestamp-clock.timestamp;
    [self.pattern setNeedsDisplay];
}
@end

int main(int argc,char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MIOSMotionApp.class)); }
}
