#import <Foundation/Foundation.h>
#import <signal.h>
#import "capture.h"

#ifndef MIOS_COMMIT
#error The capture program must identify its source commit.
#endif

extern int inspectEncoderCompatibility(void);

int main(int argc, char **argv) {
    @autoreleasepool {
        signal(SIGPIPE, SIG_IGN);
        if (argc == 2 && !strcmp(argv[1], "--version")) { puts(MIOS_COMMIT); return 0; }
        if (argc == 2 && !strcmp(argv[1], "--capabilities")) return inspectEncoderCompatibility();
        if (argc < 2 || strcmp(argv[1], "--serve")) {
            fprintf(stderr, "Usage: mios-capture --version | --capabilities | --serve [--codec h264|hevc] [--output-height N] [--fps N] [--bitrate N]\n"); return 2;
        }
        unsigned height = 2160, fps = 60, bitrate = 40000000;
        bool hevc = false;
        for (int i = 2; i < argc; ++i) {
            const char *option = argv[i];
            if (++i == argc) { fprintf(stderr, "Missing value for %s\n", option); return 2; }
            if (!strcmp(option, "--codec")) {
                if (strcmp(argv[i], "h264") && strcmp(argv[i], "hevc")) { fprintf(stderr, "Unsupported codec\n"); return 2; }
                hevc = !strcmp(argv[i], "hevc");
            } else {
                char *end;
                unsigned long value = strtoul(argv[i], &end, 10);
                bool valid = argv[i][0] && !*end;
                if (!strcmp(option, "--output-height")) { valid = valid && value >= 64 && value <= 2160 && value % 8 == 0; height = (unsigned)value; }
                else if (!strcmp(option, "--fps")) { valid = valid && (value == 30 || value == 60); fps = (unsigned)value; }
                else if (!strcmp(option, "--bitrate")) { valid = valid && value >= 100000 && value <= 200000000; bitrate = (unsigned)value; }
                else valid = false;
                if (!valid) { fprintf(stderr, "Invalid capture setting: %s\n", option); return 2; }
            }
        }
        MIOSCaptureSettings settings = {.height=height, .fps=fps, .bitrate=bitrate, .hevc=hevc};
        for (;;) {
            int result;
            @autoreleasepool {
                settings.reconfigure = false;
                result = captureEncodedFrames(0, false, settings.hevc, settings.height, settings.fps, settings.bitrate, 2, !settings.hevc, true, true, &settings);
            }
            if (result || !settings.reconfigure) return result;
        }
    }
}
