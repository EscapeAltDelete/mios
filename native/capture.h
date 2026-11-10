#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "../common/protocol.h"

typedef struct { unsigned width, height, maximumFPS; } MIOSNativeDisplay;
const MIOSNativeDisplay *nativeDisplay(void);
#ifdef __OBJC__
@class NSDictionary;
NSDictionary *encoderTransferProperties(unsigned, unsigned);
#endif

typedef enum { MIOSReadCommand, MIOSReadBitrate, MIOSReadMode, MIOSReadClock } MIOSControlKind;
typedef union { uint64_t word; MIOSWireMode mode; } MIOSControlData;
typedef struct {
    MIOSControlData incoming;
    MIOSControlKind pending;
    size_t used;
} MIOSControlState;

typedef struct {
    unsigned height, fps, bitrate;
    bool hevc, reconfigure;
    _Atomic(bool) diagnostics;
    uint64_t sequence;
    // Parser state belongs to the connection, including bytes split across sessions.
    MIOSControlState control;
} MIOSCaptureSettings;

int captureSession(MIOSCaptureSettings *);
