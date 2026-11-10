#import <Foundation/Foundation.h>
#import <CoreGraphics/CGGeometry.h>
#import <mach/mach.h>
#import <dlfcn.h>
#import <unistd.h>
#import <errno.h>
#import <string.h>
#import <sys/event.h>
#import <time.h>
#import "../common/protocol.h"

@interface MIOSCoordinateSpace : NSObject
- (CGRect)bounds;
@end
@interface MIOSScreen : NSObject
+ (instancetype)mainScreen;
- (MIOSCoordinateSpace *)fixedCoordinateSpace;
@end

extern int writeAll(const void *, size_t);

static uint64_t inputTimeNS(void) {
    struct timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_nsec;
}

static int readInput(int events, void *data, size_t size, uint64_t deadline) {
    size_t used = 0;
    while (used < size) {
        uint64_t now = inputTimeNS();
        if (now >= deadline) return -ETIMEDOUT;
        uint64_t remaining = deadline - now;
        struct timespec timeout = {(time_t)(remaining / 1000000000), (long)(remaining % 1000000000)};
        struct kevent event;
        int ready = kevent(events, NULL, 0, &event, 1, &timeout);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) return -errno;
        if (!ready) return -ETIMEDOUT;
        if (event.flags & EV_ERROR) return -(int)event.data;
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
    CFTypeRef touch = create(kCFAllocatorDefault, (__bridge CFDictionaryRef)properties);
    if (!touch) { fprintf(stderr, "Create native remote digitizer failed\n"); return 1; }
    int (^ready)(CFTypeRef) = ^int(CFTypeRef device) {
        uint32_t service = copyService(device);
        if (!service) return ENODEV;
        mach_timespec_t timeout = {1, 0};
        int status = waitQuiet(service, &timeout); releaseService(service); return status;
    };
    int result = ready(touch);
    if (result) { fprintf(stderr, "Publish native digitizer: %d\n", result); CFRelease(touch); return 1; }
    // Standard USB HID six-key keyboard. The keyboard is optional so a missing
    // iOS HID service cannot disable otherwise working remote touch.
    const uint8_t keyboardDescriptor[] = {
        0x05,0x01,0x09,0x06,0xa1,0x01,0x05,0x07,0x19,0xe0,0x29,0xe7,
        0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x08,0x81,0x02,
        0x75,0x08,0x95,0x01,0x81,0x03,
        0x05,0x07,0x19,0x00,0x2a,0xff,0x00,0x15,0x00,0x26,0xff,0x00,
        0x75,0x08,0x95,0x06,0x81,0x00,0xc0
    };
    NSDictionary *keyboardProperties = @{
        @"ReportDescriptor":[NSData dataWithBytes:keyboardDescriptor length:sizeof keyboardDescriptor],
        @"Product":@"mios remote keyboard", @"Transport":@"Virtual",
        @"Built-In":@YES, @"PrimaryUsagePage":@1, @"PrimaryUsage":@6
    };
    CFTypeRef keyboard = create(kCFAllocatorDefault, (__bridge CFDictionaryRef)keyboardProperties);
    if (keyboard) {
        int status = ready(keyboard);
        if (status) {
            fprintf(stderr, "Publish native keyboard: %d\n", status);
            CFRelease(keyboard); keyboard = NULL;
        }
    } else fprintf(stderr, "Create native keyboard unavailable\n");
    const uint8_t homeDescriptor[] = {
        0x05,0x0c,0x09,0x01,0xa1,0x01,0x09,0x40,
        0x15,0x00,0x25,0x01,0x75,0x01,0x95,0x01,0x81,0x02,
        0x75,0x07,0x95,0x01,0x81,0x03,0xc0
    };
    NSDictionary *homeProperties = @{
        @"ReportDescriptor":[NSData dataWithBytes:homeDescriptor length:sizeof homeDescriptor],
        @"Product":@"mios Home button", @"Transport":@"Virtual",
        @"Built-In":@YES, @"PrimaryUsagePage":@12, @"PrimaryUsage":@1
    };
    CFTypeRef home = create(kCFAllocatorDefault, (__bridge CFDictionaryRef)homeProperties);
    if (home) {
        int status = ready(home);
        if (status) {
            fprintf(stderr, "Publish native Home button: %d\n", status);
            CFRelease(home); home = NULL;
        }
    } else fprintf(stderr, "Create native Home button unavailable\n");
    uint8_t homeState = 0;
    int events = kqueue();
    struct kevent inputEvent;
    EV_SET(&inputEvent, STDIN_FILENO, EVFILT_READ, EV_ADD, 0, 0, NULL);
    if (events < 0 || kevent(events, &inputEvent, 1, NULL, 0, NULL) < 0) {
        int failure = errno;
        if (events >= 0) close(events);
        if (home) CFRelease(home);
        if (keyboard) CFRelease(keyboard);
        CFRelease(touch); fprintf(stderr, "Register native input readiness: %d\n", failure); return 1;
    }
    uint8_t contacts[13] = {0};
    contacts[0] = contacts[6] = 4; contacts[1] = 1; contacts[7] = 2;
    uint8_t keys[8] = {};
    MIOSWireInputFormat format = {MIOS_INPUT_MAGIC, MIOS_INPUT_VERSION, xMax + 1, yMax + 1, 2,
        MIOS_INPUT_CAP_TOUCH | (keyboard ? MIOS_INPUT_CAP_KEYBOARD : 0) | (home ? MIOS_INPUT_CAP_HOME : 0)};
    result = writeAll(&format, sizeof format);
    uint64_t sequence = 0, deadline = inputTimeNS() + MIOS_INPUT_TIMEOUT_NS;
    while (!result) {
        MIOSWireInput input;
        int received = readInput(events, &input, sizeof input, deadline);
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
            if (!keyboard || input.active || input.x0 || input.y0 || input.x1 || input.y1 ||
                input.down > 1 || !((input.key >= 4 && input.key <= 0xa4) ||
                (input.key >= 0xe0 && input.key <= 0xe7))) { result = EPROTO; break; }
            bool changed = false;
            if (input.key >= 0xe0) {
                uint8_t mask = (uint8_t)(1u << (input.key - 0xe0));
                uint8_t next = input.down ? (keys[0] | mask) : (keys[0] & ~mask);
                changed = keys[0] != next; keys[0] = next;
            } else {
                int existing = -1, empty = -1;
                for (int i = 2; i < 8; ++i) {
                    if (keys[i] == input.key) existing = i;
                    if (!keys[i] && empty < 0) empty = i;
                }
                if (input.down && existing < 0) {
                    if (empty < 0) { result = ENOSPC; break; }
                    keys[empty] = (uint8_t)input.key; changed = true;
                } else if (!input.down && existing >= 0) {
                    keys[existing] = 0; changed = true;
                }
            }
            if (changed) result = report(keyboard, keys, sizeof keys);
        } else if (input.type == MIOS_INPUT_HOME) {
            if (!home || input.active || input.x0 || input.y0 || input.x1 || input.y1 || input.key || input.down > 1) { result = EPROTO; break; }
            if (homeState != input.down) {
                homeState = (uint8_t)input.down;
                result = report(home, &homeState, sizeof homeState);
            }
        } else if (input.type == MIOS_INPUT_RELEASE || input.type == MIOS_INPUT_KEEPALIVE) {
            if (input.active || input.x0 || input.y0 || input.x1 || input.y1 || input.key || input.down) { result = EPROTO; break; }
            if (input.type == MIOS_INPUT_RELEASE) {
                contacts[0] = contacts[6] = 4; contacts[12] = 0;
                result = report(touch, contacts, sizeof contacts);
                if (homeState) {
                    homeState = 0;
                    int released = report(home, &homeState, sizeof homeState);
                    if (!result) result = released;
                }
                if (keyboard) {
                    memset(keys, 0, sizeof keys);
                    int released = report(keyboard, keys, sizeof keys);
                    if (!result) result = released;
                }
            }
        } else { result = EPROTO; break; }
        if (!result) deadline = inputTimeNS() + MIOS_INPUT_TIMEOUT_NS;
    }
    close(events);
    contacts[0] = contacts[6] = 4; contacts[12] = 0;
    int released = report(touch, contacts, sizeof contacts);
    if (released && result) fprintf(stderr, "Release native contacts: %d\n", released);
    if (!result) result = released;
    if (keyboard) {
        memset(keys, 0, sizeof keys);
        int releasedKeys = report(keyboard, keys, sizeof keys);
        if (releasedKeys && result) fprintf(stderr, "Release native keys: %d\n", releasedKeys);
        if (!result) result = releasedKeys;
        CFRelease(keyboard);
    }
    if (home) {
        if (homeState) {
            homeState = 0;
            int releasedHome = report(home, &homeState, sizeof homeState);
            if (releasedHome && result) fprintf(stderr, "Release native Home button: %d\n", releasedHome);
            if (!result) result = releasedHome;
        }
        CFRelease(home);
    }
    CFRelease(touch);
    if (result) fprintf(stderr, "Native remote input: %d\n", result);
    return result ? 1 : 0;
}
