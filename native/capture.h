#pragma once
#include <stdbool.h>
#include <stddef.h>
#include "../common/protocol.h"

typedef struct { unsigned width, height, maximumFPS; } MIOSNativeDisplay;
const MIOSNativeDisplay *nativeDisplay(void);
#ifdef __OBJC__
#import <VideoToolbox/VideoToolbox.h>
#define MIOS_SOURCE_FORMAT kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange
bool createHardwareEncoder(unsigned width, unsigned height, MIOSWireMode, VTCompressionOutputCallback,
    void *context, VTCompressionSessionRef *session);
#endif

typedef enum { MIOSReadCommand, MIOSReadMode, MIOSReadClock } MIOSControlKind;
typedef union { uint64_t word; MIOSWireMode mode; } MIOSControlData;
typedef struct {
    unsigned credits;
    MIOSControlData incoming;
    MIOSControlKind pending;
    size_t used;
} MIOSControlState;

typedef struct {
    unsigned credits;
    unsigned height, fps, bitrate;
    bool hevc, reconfigure;
    _Atomic(bool) diagnostics;
    uint64_t sequence;
    // Parser state belongs to the connection, including bytes split across sessions.
    MIOSControlState control;
} MIOSCaptureSettings;

int captureSession(MIOSCaptureSettings *);
