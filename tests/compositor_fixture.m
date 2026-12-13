#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <QuartzCore/CADisplayLink.h>
#import <fcntl.h>
#import <sys/mman.h>
#import <unistd.h>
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
    FixtureData *data;
    uint32_t nonce, serial;
    int64_t clockOffset;
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    (void)application; (void)options;
    int fd=open(FIXTURE_PATH,O_CREAT|O_EXCL|O_RDWR|O_NOFOLLOW,0600);
    if (fd<0) return NO;
    if (ftruncate(fd,sizeof(FixtureData))) { close(fd); return NO; }
    data=mmap(NULL,sizeof(FixtureData),PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    close(fd);
    if (data==MAP_FAILED) {data=NULL; return NO;}
    nonce=arc4random_uniform(65535)+1;
    atomic_store(&data->nonce,nonce);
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
- (void)applicationDidBecomeActive:(UIApplication *)application {
    (void)application;
    if (!data || !pipeline) return;
    self.link=[CADisplayLink displayLinkWithTarget:self selector:@selector(draw:)];
    [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,11*NSEC_PER_SEC),dispatch_get_main_queue(),^{ [self stop]; });
}
- (void)stop {
    if (data) atomic_store(&data->active,0);
    [self.link invalidate];
    self.link=nil;
}
- (void)applicationWillResignActive:(UIApplication *)application { (void)application; [self stop]; }
- (void)draw:(CADisplayLink *)link {
    (void)link;
    if (serial+1>=FixtureSize) { [self stop]; return; }
    id<CAMetalDrawable> drawable=[metalLayer nextDrawable];
    if (!drawable) return;
    uint32_t number=++serial;
    uint32_t params[]={ (uint32_t)drawable.texture.width, (uint32_t)drawable.texture.height, number, nonce };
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
    FixtureFrame *frame=&data->frames[number];
    int64_t offset=clockOffset;
    [command addCompletedHandler:^(id<MTLCommandBuffer> completed) {
        if (completed.status==MTLCommandBufferStatusCompleted && completed.GPUEndTime>0)
            atomic_store(&frame->gpuEnd,(uint64_t)((int64_t)(completed.GPUEndTime*1e9)+offset));
    }];
    [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
        if (shown.presentedTime>0) atomic_store(&frame->presented,(uint64_t)((int64_t)(shown.presentedTime*1e9)+offset));
    }];
    [command presentDrawable:drawable];
    [command commit];
    atomic_store(&data->active,fixtureNow());
}
@end

int main(int argc,char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(FixtureApp.class)); }
}
