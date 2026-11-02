#import <Foundation/Foundation.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <mach-o/getsect.h>

extern size_t IOSurfaceGetWidth(IOSurfaceRef);
extern size_t IOSurfaceGetHeight(IOSurfaceRef);
extern uint32_t IOSurfaceGetPixelFormat(IOSurfaceRef);
extern uint32_t IOSurfaceGetID(IOSurfaceRef);

extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern mach_port_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef);
extern CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t, CFStringRef, CFAllocatorRef, uint32_t);
extern kern_return_t IOObjectRelease(mach_port_t);
extern kern_return_t IOServiceOpen(mach_port_t, task_t, uint32_t, mach_port_t *);
extern kern_return_t IOServiceClose(mach_port_t);
extern kern_return_t IOConnectCallStructMethod(mach_port_t, uint32_t, const void *, size_t, void *, size_t *);

static NSMutableDictionary *inspectCode(NSString *name, const void *address) {
    NSMutableData *code = [NSMutableData dataWithLength:4096];
    vm_size_t length = 0;
    kern_return_t error = vm_read_overwrite(mach_task_self(),
        (vm_address_t)address, code.length, (vm_address_t)code.mutableBytes, &length);
    if (error) { fprintf(stderr, "Read %s: %d\n", name.UTF8String, error); return nil; }
    code.length = length;
    return [@{@"name":name, @"address":@((uintptr_t)address),
              @"code_base64":[code base64EncodedStringWithOptions:0]} mutableCopy];
}

int inspectAPIs(void) {
    NSArray *paths = @[
        @"/System/Library/Frameworks/IOSurface.framework/IOSurface",
        @"/System/Library/PrivateFrameworks/IOSurfaceAccelerator.framework/IOSurfaceAccelerator",
        @"/System/Library/PrivateFrameworks/IOMobileFramebuffer.framework/IOMobileFramebuffer",
        @"/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
        @"/System/Library/Frameworks/MediaToolbox.framework/MediaToolbox"
    ];
    NSArray *symbols = @[
        @"IOSurfaceAcceleratorCaptureSurface", @"IOSurfaceAcceleratorTransferSurfaceWithSwap",
        @"IOSurfaceAcceleratorConditionalTransferSurfaceWithSwap",
        @"IOSurfaceAcceleratorTransformSurface", @"IOSurfaceLock", @"IOSurfaceUnlock",
        @"IOMobileFramebufferGetMainDisplay", @"IOMobileFramebufferCopyLayerDisplayedSurface",
        @"IOMobileFramebufferGetTypeID",
        @"IOMobileFramebufferSwapWait", @"IOMobileFramebufferSwapBegin",
        @"IOMobileFramebufferSwapEnd", @"CARenderServerCaptureDisplay",
        @"CARenderServerRenderDisplay", @"FigVirtualDisplaySessionCreateWithConfiguration",
        @"FigVirtualDisplaySessionRemoteFrameReceiverCreate"
    ];
    NSMutableArray *libraries = [NSMutableArray array];
    for (NSString *path in paths) {
        void *handle = dlopen(path.UTF8String, RTLD_NOW | RTLD_LOCAL);
        if (!handle) { fprintf(stderr, "Library load failed: %s\n", dlerror()); return 1; }
        NSMutableArray *entries = [NSMutableArray array];
        for (NSString *name in symbols) {
            void *address = dlsym(handle, name.UTF8String);
            if (!address) continue;
            NSDictionary *entry = inspectCode(name, address);
            if (!entry) { dlclose(handle); return 1; }
            [entries addObject:entry];
        }
        NSMutableDictionary *library = [@{@"path":path, @"symbols":entries} mutableCopy];
        if ([path containsString:@"MediaToolbox.framework"] || [path containsString:@"QuartzCore.framework"]) {
            Dl_info image = {0};
            const char *anchor = [path containsString:@"MediaToolbox.framework"] ?
                "FigVirtualDisplaySessionCreateWithConfiguration" : "CARenderServerCaptureDisplay";
            if (!dladdr(dlsym(handle, anchor), &image)) {
                fprintf(stderr, "Graphics image lookup failed\n"); dlclose(handle); return 1;
            }
            unsigned long length = 0;
            const uint8_t *strings = getsectiondata(image.dli_fbase, "__TEXT", "__cstring", &length);
            if (!strings) { fprintf(stderr, "Graphics strings absent\n"); dlclose(handle); return 1; }
            library[@"strings_base64"] = [[NSData dataWithBytesNoCopy:(void *)strings length:length
                freeWhenDone:NO] base64EncodedStringWithOptions:0];
        }
        if ([path containsString:@"MediaToolbox.framework"]) {
            for (NSString *name in @[@"FigScreenCaptureConfiguration", @"FigScreenCaptureController"]) {
                Class cls = NSClassFromString(name);
                if (!cls) { fprintf(stderr, "Class absent: %s\n", name.UTF8String); dlclose(handle); return 1; }
                for (unsigned meta = 0; meta < 2; ++meta) {
                    unsigned count = 0;
                    Method *methods = class_copyMethodList(meta ? object_getClass(cls) : cls, &count);
                    for (unsigned i = 0; i < count; ++i) {
                        NSString *label = [NSString stringWithFormat:@"%c[%@ %s]", meta ? '+' : '-',
                            name, sel_getName(method_getName(methods[i]))];
                        NSMutableDictionary *entry = inspectCode(label, (const void *)method_getImplementation(methods[i]));
                        if (!entry) { free(methods); dlclose(handle); return 1; }
                        entry[@"encoding"] = @(method_getTypeEncoding(methods[i]));
                        [entries addObject:entry];
                    }
                    free(methods);
                }
            }
            id config = [NSClassFromString(@"FigScreenCaptureConfiguration") new];
            if (!config) { fprintf(stderr, "Capture configuration allocation failed\n"); dlclose(handle); return 1; }
            ((void (*)(id, SEL, CGSize))objc_msgSend)(config, sel_registerName("setSize:"), (CGSize){1620, 2160});
            ((void (*)(id, SEL, uint32_t))objc_msgSend)(config, sel_registerName("setPixelFormat:"), 0x42475241);
            CFDictionaryRef options = ((CFDictionaryRef (*)(id, SEL))objc_msgSend)(config, sel_registerName("getFVDOptions"));
            library[@"capture_configuration"] = [(__bridge NSDictionary *)options description];
        }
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
    service = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching("AppleM2ScalerCSCDriver"));
    if (service) {
        mach_port_t connection = MACH_PORT_NULL;
        kern_return_t result = IOServiceOpen(service, mach_task_self(), 0, &connection);
        IOObjectRelease(service);
        report[@"accelerator_open_result"] = @(result);
        if (!result) {
            // The matching kernel's selector-0 handler reads no arguments and
            // unconditionally returns Unsupported. This checks that capability.
            report[@"accelerator_capture_entry_result"] = @(IOConnectCallStructMethod(connection, 0, NULL, 0, NULL, NULL));
            result = IOServiceClose(connection);
            if (result) { fprintf(stderr, "Accelerator inspection close: %d\n", result); return 1; }
        }
    }
    NSData *json = [NSJSONSerialization dataWithJSONObject:report options:0 error:&error];
    if (!json) { fprintf(stderr, "API report: %s\n", error.description.UTF8String); return 1; }
    if (fwrite(json.bytes, 1, json.length, stdout) != json.length || fflush(stdout)) {
        fprintf(stderr, "API report export failed\n"); return 1;
    }
    return 0;
}
