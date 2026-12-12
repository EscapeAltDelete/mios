#import <Foundation/Foundation.h>
#import <signal.h>
#import <sys/resource.h>
#import <time.h>
#import "capture.h"
#import <string.h>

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
        if (writeAll("READY\n", 6)) return 1;
        const uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (exportCapabilities(cache) || writeAll("\n", 1)) return 1;
        struct rusage usage;
        if (!getrusage(RUSAGE_SELF,&usage))
            fprintf(stderr,"MIOS_STARTUP_NATIVE {\"capability_ns\":%llu,\"cpu_us\":%llu,\"peak_bytes\":%llu}\n",
                (unsigned long long)(clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start),
                (unsigned long long)(usage.ru_utime.tv_sec+usage.ru_stime.tv_sec)*1000000+usage.ru_utime.tv_usec+usage.ru_stime.tv_usec,
                (unsigned long long)usage.ru_maxrss);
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
