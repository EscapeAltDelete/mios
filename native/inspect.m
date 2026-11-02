#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <mach/mach_vm.h>

int inspectAPIs(void) {
    NSArray *paths = @[
        @"/System/Library/Frameworks/IOSurface.framework/IOSurface",
        @"/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator",
        @"/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer"
    ];
    NSArray *symbols = @[
        @"IOSurfaceAcceleratorCaptureSurface", @"IOSurfaceAcceleratorTransferSurfaceWithSwap",
        @"IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap",
        @"IOSurfaceAcceleratorTransformSurface", @"IOSurfaceLock", @"IOSurfaceUnlock",
        @"IOMobileFramebufferGetMainDisplay", @"IOMobileFramebufferCopyLayerDisplayedSurface",
        @"IOMobileFramebufferSwapWait", @"IOMobileFramebufferSwapBegin",
        @"IOMobileFramebufferSwapEnd"
    ];
    NSMutableArray *libraries = [NSMutableArray array];
    for (NSString *path in paths) {
        void *handle = dlopen(path.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (!handle) { fprintf(stderr, "Library load failed: %s\n", dlerror()); return 1; }
        NSMutableArray *entries = [NSMutableArray array];
        for (NSString *name in symbols) {
            void *address = dlsym(handle, name.UTF8String);
            if (!address) continue;
            NSMutableData *code = [NSMutableData dataWithLength:4096];
            mach_vm_size_t length = 0;
            kern_return_t error = mach_vm_read_overwrite(mach_task_self(),
                (mach_vm_address_t)address, code.length, (mach_vm_address_t)code.mutableBytes, &length);
            if (error) { fprintf(stderr, "Read %s: %d\n", name.UTF8String, error); dlclose(handle); return 1; }
            code.length = length;
            [entries addObject:@{@"name":name, @"address":@((uintptr_t)address),
                                 @"code_base64":[code base64EncodedStringWithOptions:0]}];
        }
        NSMutableDictionary *library = [@{@"path":path, @"symbols":entries} mutableCopy];
        if ([path containsString:@"IOMobileFramebuffer.framework"]) {
            kern_return_t (*getMain)(void **) = dlsym(handle, "IOMobileFramebufferGetMainDisplay");
            kern_return_t (*copyLayer)(void *, uint32_t, CFTypeRef *) = dlsym(handle, "IOMobileFramebufferCopyLayerDisplayedSurface");
            kern_return_t (*closeDisplay)(void *) = dlsym(handle, "IOMobileFramebufferClose");
            if (!getMain || !copyLayer || !closeDisplay) {
                fprintf(stderr, "Display inspection entry point missing\n"); dlclose(handle); return 1;
            }
            void *display = NULL;
            kern_return_t error = getMain(&display);
            library[@"open_result"] = @(error);
            if (!error) {
                NSMutableArray *layers = [NSMutableArray array];
                for (uint32_t layer = 0; layer < 4; ++layer) {
                    CFTypeRef surface = NULL;
                    error = copyLayer(display, layer, &surface);
                    [layers addObject:@{@"layer":@(layer), @"result":@(error), @"surface_returned":@(surface != NULL)}];
                    if (surface) CFRelease(surface);
                }
                library[@"layers"] = layers;
                library[@"close_result"] = @(closeDisplay(display));
            }
        }
        [libraries addObject:library];
        dlclose(handle);
    }
    NSError *error = nil;
    NSData *json = [NSJSONSerialization dataWithJSONObject:@{@"libraries":libraries} options:0 error:&error];
    if (!json) { fprintf(stderr, "API report: %s\n", error.description.UTF8String); return 1; }
    if (fwrite(json.bytes, 1, json.length, stdout) != json.length || fflush(stdout)) {
        fprintf(stderr, "API report export failed\n"); return 1;
    }
    return 0;
}
