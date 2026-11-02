#pragma once
#include <stdbool.h>
#include "../common/protocol.h"

typedef struct {
    unsigned height, fps, bitrate;
    bool hevc, reconfigure;
    uint64_t sequence;
} MIOSCaptureSettings;

int captureSession(MIOSCaptureSettings *);
