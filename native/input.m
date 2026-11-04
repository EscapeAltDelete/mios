#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <mach/mach.h>
#import <dlfcn.h>
#import <unistd.h>
#import <errno.h>
#import <string.h>
#import "../common/protocol.h"

@interface MIOSCoordinateSpace : NSObject
- (CGRect)bounds;
@end
@interface MIOSScreen : NSObject
+ (instancetype)mainScreen;
- (MIOSCoordinateSpace *)fixedCoordinateSpace;
@end

extern int writeAll(const void *, size_t);

static int readInput(void *data, size_t size) {
    size_t used = 0;
    while (used < size) {
        ssize_t count = read(STDIN_FILENO, (uint8_t *)data + used, size - used);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) return -errno;
        if (!count) return used ? -EPROTO : 0;
        used += (size_t)count;
    }
    return 1;
}

int serveInput(void) {
    void *library = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW | RTLD_GLOBAL);
    CFTypeRef (*create)(CFAllocatorRef,CFDictionaryRef) = library ? dlsym(library, "IOHIDUserDeviceCreate") : NULL;
    int (*report)(CFTypeRef,const uint8_t *,CFIndex) = library ? dlsym(library, "IOHIDUserDeviceHandleReport") : NULL;
    uint32_t (*copyService)(CFTypeRef) = library ? dlsym(library, "IOHIDUserDeviceCopyService") : NULL;
    kern_return_t (*waitQuiet)(uint32_t,mach_timespec_t *) = library ? dlsym(library, "IOServiceWaitQuiet") : NULL;
    kern_return_t (*releaseService)(uint32_t) = library ? dlsym(library, "IOObjectRelease") : NULL;
    if (!create || !report || !copyService || !waitQuiet || !releaseService || !dlopen("/System/Library/Frameworks/UIKit.framework/UIKit", RTLD_NOW | RTLD_GLOBAL)) {
        fprintf(stderr, "Required native input interfaces are unavailable\n"); return 1;
    }
    MIOSScreen *screen = [NSClassFromString(@"UIScreen") mainScreen];
    CGRect bounds = screen.fixedCoordinateSpace.bounds;
    if (bounds.size.width < 2 || bounds.size.height < 2 || bounds.size.width > 65536 || bounds.size.height > 65536) {
        fprintf(stderr, "Invalid native input coordinate space\n"); return 1;
    }
    unsigned xMax = (unsigned)bounds.size.width - 1, yMax = (unsigned)bounds.size.height - 1;
    NSMutableData *descriptor = [NSMutableData data];
    const uint8_t prefix[] = {0x05,0x0d,0x09,0x04,0xa1,0x01}; [descriptor appendBytes:prefix length:sizeof prefix];
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t finger[] = {
            0x05,0x0d,0x09,0x22,0xa1,0x02,0x09,0x42,0x09,0x32,0x09,0x47,
            0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x03,0x81,0x02,
            0x75,0x05,0x95,0x01,0x81,0x03,0x09,0x51,0x75,0x08,0x95,0x01,0x25,0x7f,0x81,0x02,
            0x05,0x01,0x09,0x30,0x16,0x00,0x00,0x26,(uint8_t)xMax,(uint8_t)(xMax >> 8),0x75,0x10,0x95,0x01,0x81,0x02,
            0x09,0x31,0x26,(uint8_t)yMax,(uint8_t)(yMax >> 8),0x81,0x02,0xc0
        };
        [descriptor appendBytes:finger length:sizeof finger];
    }
    const uint8_t suffix[] = {0x05,0x0d,0x09,0x54,0x15,0x00,0x25,0x02,0x75,0x08,0x95,0x01,0x81,0x02,0xc0};
    [descriptor appendBytes:suffix length:sizeof suffix];
    NSDictionary *properties = @{@"ReportDescriptor":descriptor, @"Product":@"mios remote touch", @"Transport":@"Virtual",
        @"Built-In":@YES, @"DisplayIntegrated":@YES, @"DigitizerCollectionDispatch":@YES};
    CFTypeRef touch = create(kCFAllocatorDefault, (__bridge CFDictionaryRef)properties), keyboard = NULL;
    if (!touch) { fprintf(stderr, "Create native remote digitizer failed\n"); return 1; }
    int (^ready)(CFTypeRef) = ^int(CFTypeRef device) {
        uint32_t service = copyService(device);
        if (!service) return ENODEV;
        mach_timespec_t timeout = {1, 0};
        int status = waitQuiet(service, &timeout); releaseService(service); return status;
    };
    int result = ready(touch);
    if (result) { fprintf(stderr, "Publish native digitizer: %d\n", result); CFRelease(touch); return 1; }
    uint8_t contacts[13] = {0}, keys[29] = {0};
    contacts[0] = contacts[6] = 4; contacts[1] = 1; contacts[7] = 2;
    MIOSWireInputFormat format = {MIOS_INPUT_MAGIC, 1, xMax + 1, yMax + 1, 2, 3};
    result = writeAll(&format, sizeof format);
    uint64_t sequence = 0;
    while (!result) {
        MIOSWireInput input;
        int received = readInput(&input, sizeof input);
        if (received <= 0) { result = -received; break; }
        if (input.magic != MIOS_INPUT_MAGIC || input.sequence != sequence++ || input.reserved) { result = EPROTO; break; }
        if (input.type == MIOS_INPUT_TOUCH) {
            if (input.active > 3 || input.key || input.down) { result = EPROTO; break; }
            uint16_t positions[] = {input.x0, input.y0, input.x1, input.y1};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned x = ((uint32_t)positions[i * 2] * xMax + 32767) / 65535;
                unsigned y = ((uint32_t)positions[i * 2 + 1] * yMax + 32767) / 65535;
                uint8_t *finger = contacts + i * 6;
                finger[0] = input.active & (1u << i) ? 7 : 4;
                finger[2] = (uint8_t)x; finger[3] = (uint8_t)(x >> 8); finger[4] = (uint8_t)y; finger[5] = (uint8_t)(y >> 8);
            }
            contacts[12] = (input.active & 1) + ((input.active >> 1) & 1);
            result = report(touch, contacts, sizeof contacts);
        } else if (input.type == MIOS_INPUT_KEY) {
            if (input.active || input.x0 || input.y0 || input.x1 || input.y1 || input.key < 4 || input.key > 231 || input.down > 1) { result = EPROTO; break; }
            if (!keyboard && input.down) {
                const uint8_t keyDescriptor[] = {0x05,0x01,0x09,0x06,0xa1,0x01,0x05,0x07,0x19,0x00,0x29,0xe7,
                    0x15,0x00,0x25,0x01,0x75,0x01,0x95,0xe8,0x81,0x02,0xc0};
                NSDictionary *keyProperties = @{@"ReportDescriptor":[NSData dataWithBytes:keyDescriptor length:sizeof keyDescriptor],
                    @"Product":@"mios remote keyboard", @"Transport":@"Virtual", @"Built-In":@YES};
                keyboard = create(kCFAllocatorDefault, (__bridge CFDictionaryRef)keyProperties);
                if (!keyboard) { result = ENODEV; break; }
                result = ready(keyboard);
                if (result) break;
            }
            uint8_t mask = (uint8_t)(1u << (input.key % 8));
            if (input.down) keys[input.key / 8] |= mask; else keys[input.key / 8] &= (uint8_t)~mask;
            if (keyboard) result = report(keyboard, keys, sizeof keys);
        } else if (input.type == MIOS_INPUT_RELEASE) {
            if (input.active || input.x0 || input.y0 || input.x1 || input.y1 || input.key || input.down) { result = EPROTO; break; }
            contacts[0] = contacts[6] = 4; contacts[12] = 0; memset(keys, 0, sizeof keys);
            result = report(touch, contacts, sizeof contacts);
            if (!result && keyboard) result = report(keyboard, keys, sizeof keys);
        } else { result = EPROTO; break; }
    }
    contacts[0] = contacts[6] = 4; contacts[12] = 0; memset(keys, 0, sizeof keys);
    int released = report(touch, contacts, sizeof contacts);
    if (!result) result = released;
    if (keyboard) { released = report(keyboard, keys, sizeof keys); if (!result) result = released; CFRelease(keyboard); }
    CFRelease(touch);
    if (result) fprintf(stderr, "Native remote input: %d\n", result);
    return result ? 1 : 0;
}
