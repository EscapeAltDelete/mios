#import <Foundation/Foundation.h>
#import <signal.h>
#import <time.h>
#import "capture.h"
#import <string.h>

#ifndef MIOS_COMMIT
#error The capture program must identify its source commit.
#endif

extern int exportCapabilities(NSString *cachePath);
extern int readInitialMode(MIOSWireMode *);
extern int serveAudio(unsigned);
extern int serveInput(void);
extern int serveDaemon(const char *, const char *);
extern int serveConnection(const char *, const char *, uint64_t);
extern int writeAll(const void *, size_t);

int main(int argc, char **argv) {
    uint64_t started=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        if (argc == 3 && !strcmp(argv[1], "--daemon")) return serveDaemon(argv[2], argv[0]);
        if (argc == 4 && !strcmp(argv[1], "--connection")) return serveConnection(argv[2], argv[0], started-strtoull(argv[3],NULL,10));
        if (argc == 2 && !strcmp(argv[1], "--version")) { puts(MIOS_COMMIT); return 0; }
        if (argc == 2 && !strcmp(argv[1], "--capabilities")) return exportCapabilities(nil);
        if ((argc == 2 || argc == 5) && !strcmp(argv[1], "--audio")) return serveAudio(argc == 5 ? 256 : 512);
        if (argc == 2 && !strcmp(argv[1], "--input")) return serveInput();
        if (argc < 2 || (argc > 3 && argc != 5) || strcmp(argv[1], "--stream")) {
            fprintf(stderr, "Usage: mios-capture --version | --capabilities | --stream | --audio | --input\n"); return 2;
        }
        NSString *cache = argc >= 3 ? [NSString stringWithUTF8String:argv[2]] : nil;
        if (writeAll(MIOS_CAPTURE_READY, sizeof MIOS_CAPTURE_READY - 1)) return 1;
        const uint64_t caps=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (exportCapabilities(cache)) return 1;
        if (argc==5) fprintf(stderr,"MIOS_TRIAL_WORKER {\"connection\":%llu,\"worker\":%llu,\"caps\":%llu}\n",
            strtoull(argv[4],NULL,10),(unsigned long long)(started-strtoull(argv[3],NULL,10)),
            (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-caps));
        MIOSWireMode mode;
        int initial = readInitialMode(&mode);
        if (initial) { fprintf(stderr, "Initial capture mode: %s (%d)\n", strerror(initial), initial); return 1; }
        MIOSCaptureSettings settings = {.height=(unsigned)mode.height, .fps=(unsigned)mode.fps,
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
