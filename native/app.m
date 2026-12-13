#import <Foundation/Foundation.h>
#import <signal.h>
#import "capture.h"
#import <string.h>
#import <unistd.h>
#import <time.h>
#import <stdlib.h>

#ifndef MIOS_COMMIT
#error The capture program must identify its source commit.
#endif

extern int exportCapabilities(NSString *cachePath);
extern int readInitialMode(MIOSWireMode *);
extern int serveAudio(void);
extern int serveInput(void);
extern int serveDaemon(const char *, const char *);
extern int serveConnection(const char *, const char *);
extern int writeAll(const void *, size_t);

static uint64_t burstNow(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int usbBursts(void) {
    static const uint32_t sizes[] = {32768, 131072, 524288, 1048576, 2097152};
    unsigned char *data = malloc(sizes[4]);
    if (!data) return 1;
    for (unsigned i = 0; i < sizes[4]; ++i) data[i] = (unsigned char)((i * UINT32_C(131) + (i >> 8) * UINT32_C(17)) ^ (i >> 3));
    int result = 0;
    for (uint32_t i = 0; i < 20; ++i) {
        uint32_t header[] = {i, sizes[i % 5]};
        uint64_t begin = burstNow();
        if (writeAll(header, sizeof header) || writeAll(data, header[1])) { result = 1; break; }
        uint64_t elapsed = burstNow() - begin;
        uint64_t ack = 0;
        size_t used = 0;
        while (used < sizeof ack) {
            ssize_t got = read(STDIN_FILENO, (unsigned char *)&ack + used, sizeof ack - used);
            if (got <= 0) { result = 1; break; }
            used += (size_t)got;
        }
        if (result || ack != i) { result = 1; break; }
        fprintf(stderr, "MIOS_USB_PIPE %u %u %llu\n", i, header[1], (unsigned long long)elapsed);
    }
    free(data);
    return result;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        if (argc == 3 && !strcmp(argv[1], "--daemon")) return serveDaemon(argv[2], argv[0]);
        if (argc == 3 && !strcmp(argv[1], "--connection")) return serveConnection(argv[2], argv[0]);
        if (argc == 2 && !strcmp(argv[1], "--version")) { puts(MIOS_COMMIT); return 0; }
        if (argc == 2 && !strcmp(argv[1], "--capabilities")) return exportCapabilities(nil);
        if (argc == 2 && !strcmp(argv[1], "--audio")) return serveAudio();
        if (argc == 2 && !strcmp(argv[1], "--input")) return serveInput();
        if (argc < 2 || argc > 3 || strcmp(argv[1], "--stream")) {
            fprintf(stderr, "Usage: mios-capture --version | --capabilities | --stream | --audio | --input\n"); return 2;
        }
        NSString *cache = argc == 3 ? [NSString stringWithUTF8String:argv[2]] : nil;
        if (writeAll(MIOS_CAPTURE_READY, sizeof MIOS_CAPTURE_READY - 1) || exportCapabilities(cache)) return 1;
        MIOSWireMode mode;
        int initial = readInitialMode(&mode);
        if (initial) { fprintf(stderr, "Initial capture mode: %s (%d)\n", strerror(initial), initial); return 1; }
        NSString *state = [cache stringByDeletingLastPathComponent];
        NSString *benchmark = [state stringByAppendingPathComponent:@"targeted-benchmark"];
        if (mode.bitrate == UINT32_MAX && benchmark && [NSFileManager.defaultManager fileExistsAtPath:benchmark]) {
            alarm(10);
            return usbBursts();
        }
        NSString *credits = state ? [NSString stringWithContentsOfFile:[state stringByAppendingPathComponent:@"targeted-credits"] encoding:NSASCIIStringEncoding error:NULL] : nil;
        MIOSCaptureSettings settings = {.credits=credits.intValue == 3 ? 3u : 2u, .height=(unsigned)mode.height, .fps=(unsigned)mode.fps,
            .bitrate=(unsigned)mode.bitrate, .hevc=mode.codec == MIOS_CODEC_HEVC};
        for (;;) {
            int result;
            @autoreleasepool {
                settings.reconfigure = false;
                result = captureSession(&settings);
            }
            if (result || !settings.reconfigure) return result;
        }
    }
}
