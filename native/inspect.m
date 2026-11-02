#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <Metal/Metal.h>

extern size_t IOSurfaceGetWidth(IOSurfaceRef);
extern size_t IOSurfaceGetHeight(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);

extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern mach_port_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t, CFStringRef, CFAllocatorRef, uint32_t);
extern kern_return_t IOObjectRelease(mach_port_t);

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
        @"IOMobileFramebufferGetTypeID",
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
            vm_size_t length = 0;
            kern_return_t error = vm_read_overwrite(mach_task_self(),
                (vm_address_t)address, code.length, (vm_address_t)code.mutableBytes, &length);
            if (error) { fprintf(stderr, "Read %s: %d\n", name.UTF8String, error); dlclose(handle); return 1; }
            code.length = length;
            [entries addObject:@{@"name":name, @"address":@((uintptr_t)address),
                                 @"code_base64":[code base64EncodedStringWithOptions:0]}];
        }
        NSMutableDictionary *library = [@{@"path":path, @"symbols":entries} mutableCopy];
        if ([path containsString:@"IOMobileFramebuffer.framework"]) {
            kern_return_t (*getMain)(void **) = dlsym(handle, "IOMobileFramebufferGetMainDisplay");
            kern_return_t (*copyLayer)(void *, uint32_t, IOSurfaceRef *) = dlsym(handle, "IOMobileFramebufferCopyLayerDisplayedSurface");
            CFTypeID (*displayType)(void) = dlsym(handle, "IOMobileFramebufferGetTypeID");
            if (!getMain || !copyLayer || !displayType) {
                fprintf(stderr, "Display inspection entry point missing\n"); dlclose(handle); return 1;
            }
            void *display = NULL;
            kern_return_t error = getMain(&display);
            library[@"open_result"] = @(error);
            if (!error) {
                if (CFGetTypeID(display) != displayType()) {
                    fprintf(stderr, "Unexpected framebuffer object type\n"); dlclose(handle); return 1;
                }
                NSMutableArray *layers = [NSMutableArray array];
                for (uint32_t layer = 0; layer < 4; ++layer) {
                    IOSurfaceRef surface = NULL;
                    error = copyLayer(display, layer, &surface);
                    NSMutableDictionary *entry = [@{@"layer":@(layer), @"result":@(error),
                                                    @"surface_returned":@(surface != NULL)} mutableCopy];
                    if (surface) {
                        entry[@"width"] = @(IOSurfaceGetWidth(surface));
                        entry[@"height"] = @(IOSurfaceGetHeight(surface));
                        entry[@"pixel_format"] = @(IOSurfaceGetPixelFormat(surface));
                        entry[@"surface_id"] = @(IOSurfaceGetID(surface));
                        CFRelease(surface);
                    }
                    [layers addObject:entry];
                }
                library[@"layers"] = layers;
                CFRelease(display);
            }
        }
        [libraries addObject:library];
        dlclose(handle);
    }
    NSError *error = nil;
    NSMutableDictionary *report = [@{@"libraries":libraries} mutableCopy];
    mach_port_t service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("AppleCLCD"));
    if (service) {
        CFTypeRef power = IORegistryEntryCreateCFProperty(service, CFSTR("IOPowerManagement"), kCFAllocatorDefault, 0);
        if (power) {
            report[@"display_power"] = (__bridge id)power;
            CFRelease(power);
        }
        IOObjectRelease(service);
    }
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:&error];
    if (!json) { fprintf(stderr, "API report: %s\n", error.description.UTF8String); return 1; }
    if (fwrite(json.bytes, 1, json.length, stdout) != json.length || fflush(stdout)) {
        fprintf(stderr, "API report export failed\n"); return 1;
    }
    return 0;
}
