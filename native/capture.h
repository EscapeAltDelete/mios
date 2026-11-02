#pragma once
#include <stdbool.h>
#include "../common/protocol.h"

typedef struct {
    unsigned height, fps, bitrate;
    bool hevc, reconfigure;
    uint64_t sequence;
} MIOSCaptureSettings;

int captureEncodedFrames(unsigned, bool, bool, unsigned, unsigned, unsigned, unsigned, bool, bool, bool, MIOSCaptureSettings *);
