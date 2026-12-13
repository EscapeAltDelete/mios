#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CADisplayLink.h>
#import <notify.h>
#include <signal.h>
#import "compositor_fixture.h"

@interface FixtureView : UIView
@end
@implementation FixtureView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

@interface FixtureApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@property(nonatomic,strong) CADisplayLink *link;
@end

@implementation FixtureApp {
    CAMetalLayer *metalLayer;
    id<MTLCommandQueue> queue;
    id<MTLRenderPipelineState> pipeline;
    int activeToken, nonceToken, gpuToken, presentToken;
    uint32_t nonce, serial, scene;
    int64_t clockOffset;
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    if (notify_register_check(FIXTURE_ACTIVE,&activeToken) || notify_register_check(FIXTURE_NONCE,&nonceToken) ||
        notify_register_check(FIXTURE_GPU,&gpuToken) || notify_register_check(FIXTURE_PRESENT,&presentToken)) return NO;
    application.idleTimerDisabled=YES;
    scene=UINT32_MAX;
    [self selectScene:options[UIApplicationLaunchOptionsURLKey]];
    nonce=arc4random_uniform(65535)+1;
    notify_set_state(activeToken,0);
    notify_set_state(nonceToken,nonce);
    notify_set_state(gpuToken,0);
    notify_set_state(presentToken,0);
    uint64_t begin=fixtureNow();
    double ca=CACurrentMediaTime();
    clockOffset=(int64_t)((begin+fixtureNow())/2)-(int64_t)(ca*1e9);
    UIScreen *screen=UIScreen.mainScreen;
    self.window=[[UIWindow alloc] initWithFrame:screen.bounds];
    UIViewController *controller=[UIViewController new];
    FixtureView *view=[[FixtureView alloc] initWithFrame:screen.bounds];
    controller.view=view;
    self.window.rootViewController=controller;
    metalLayer=(CAMetalLayer *)view.layer;
    metalLayer.device=MTLCreateSystemDefaultDevice();
    metalLayer.pixelFormat=MTLPixelFormatBGRA8Unorm;
    metalLayer.drawableSize=screen.nativeBounds.size;
    metalLayer.contentsScale=screen.nativeScale;
    metalLayer.allowsNextDrawableTimeout=YES;
    queue=[metalLayer.device newCommandQueue];
    NSURL *url=[NSBundle.mainBundle URLForResource:@"Marker" withExtension:@"metallib"];
    id<MTLLibrary> library=url ? [metalLayer.device newLibraryWithURL:url error:NULL] : nil;
    MTLRenderPipelineDescriptor *description=[MTLRenderPipelineDescriptor new];
    description.vertexFunction=[library newFunctionWithName:@"vertexMain"];
    description.fragmentFunction=[library newFunctionWithName:@"fragmentMain"];
    description.colorAttachments[0].pixelFormat=metalLayer.pixelFormat;
    pipeline=[metalLayer.device newRenderPipelineStateWithDescriptor:description error:NULL];
    if (!queue || !pipeline) return NO;
    [self.window makeKeyAndVisible];
    return YES;
}
- (BOOL)selectScene:(NSURL *)url {
    if (![url.scheme isEqualToString:@"miosfixture"] || ![url.host isEqualToString:@"scene"] || url.path.length != 2)
        return NO;
    unichar value=[url.path characterAtIndex:1];
    if (value<'0' || value>'2') return NO;
    scene=value-'0';
    serial=0;
    return YES;
}
- (BOOL)application:(UIApplication *)application openURL:(NSURL *)url options:(NSDictionary *)options {
    (void)application; (void)options;
    return [self selectScene:url];
}
- (void)applicationDidBecomeActive:(UIApplication *)application {
    (void)application;
    if (!pipeline) return;
    alarm(8);
    self.link=[CADisplayLink displayLinkWithTarget:self selector:@selector(draw:)];
    [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,7750*NSEC_PER_MSEC),dispatch_get_main_queue(),^{ [self stop]; });
}
- (void)stop {
    notify_set_state(activeToken,0);
    [self.link invalidate];
    self.link=nil;
}
- (void)applicationWillResignActive:(UIApplication *)application { (void)application; [self stop]; }
- (void)draw:(CADisplayLink *)link {
    (void)link;
    if (serial+1>=FixtureSize) { [self stop]; return; }
    if (scene>2 || (scene==2 && serial>=24)) return;
    id<CAMetalDrawable> drawable=[metalLayer nextDrawable];
    if (!drawable) return;
    uint32_t number=++serial;
    uint32_t params[]={ (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height, number, scene };
    MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=drawable.texture;
    pass.colorAttachments[0].loadAction=MTLLoadActionDontCare;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    id<MTLCommandBuffer> command=[queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder=[command renderCommandEncoderWithDescriptor:pass];
    [encoder setRenderPipelineState:pipeline];
    [encoder setFragmentBytes:params length:sizeof params atIndex:0];
    [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [encoder endEncoding];
    int gpu=gpuToken, present=presentToken, active=activeToken;
    uint64_t workload=scene;
    int64_t offset=clockOffset;
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status==MTLCommandBufferStatusCompleted && completed.GPUEndTime>0) {
            uint64_t time=(uint64_t)((int64_t)(completed.GPUEndTime*1e9)+offset);
            notify_set_state(gpu,((uint64_t)number<<52)|(time&FIXTURE_CLOCK_MASK));
            notify_post(FIXTURE_GPU);
        }
    }];
    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        if (shown.presentedTime>0) {
            uint64_t time=(uint64_t)((int64_t)(shown.presentedTime*1e9)+offset);
            notify_set_state(present,((uint64_t)number<<52)|(time&FIXTURE_CLOCK_MASK));
            notify_set_state(active,((workload+1)<<52)|(time&FIXTURE_CLOCK_MASK));
            notify_post(FIXTURE_PRESENT);
        }
    }];
    [command presentDrawable:drawable];
    [command commit];
}
@end

int main(int argc,char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(FixtureApp.class)); }
}
