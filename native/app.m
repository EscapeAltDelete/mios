#import <Foundation/Foundation.h>
#import <signal.h>
#import "capture.h"
#import <string.h>

#ifndef MIOS_COMMIT
#error The capture program must identify its source commit.
#endif

unsigned miosBurstTrial;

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
        if (cache) {
            NSString *state = [cache stringByDeletingLastPathComponent];
            NSString *chosen = [NSString stringWithContentsOfFile:[state stringByAppendingPathComponent:@"burst-trial"] encoding:NSASCIIStringEncoding error:NULL];
            miosBurstTrial = (unsigned)MAX(0, MIN(4, chosen.intValue));
            cache = [state stringByAppendingPathComponent:[NSString stringWithFormat:@"burst-trial-%u.plist", miosBurstTrial]];
        }
        if (writeAll(MIOS_CAPTURE_READY, sizeof MIOS_CAPTURE_READY - 1) || exportCapabilities(cache)) return 1;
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
