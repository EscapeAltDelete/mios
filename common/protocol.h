#pragma once
#include <stdint.h>
#include <stdbool.h>

enum { MIOS_DATA = 1, MIOS_STATUS = 2, MIOS_EXIT = 3 };
typedef struct { uint32_t type, size; } MIOSRecord;

#define MIOS_CAPTURE_PROTOCOL 8u
#define MIOS_CAPTURE_READY "CAPS2\n"
#define MIOS_MAX_ENCODER_MODES 128u
#define MIOS_FRAME_MAGIC UINT32_C(0x3530494d)
#define MIOS_BOUNDARY_MAGIC UINT32_C(0x354f494d)
#define MIOS_MAX_ACCESS_UNIT (64u * 1024u * 1024u)
#define MIOS_CONSUMER_STOP UINT64_MAX
#define MIOS_CONSUMER_RESOURCES (UINT64_MAX - UINT64_C(1))
#define MIOS_CONSUMER_MODE (UINT64_MAX - UINT64_C(3))
#define MIOS_CONSUMER_CLOCK (UINT64_MAX - UINT64_C(4))
#define MIOS_CONSUMER_DIAGNOSTICS (UINT64_MAX - UINT64_C(6))
#define MIOS_CONSUMER_KEYFRAME (UINT64_MAX - UINT64_C(7))
#define MIOS_CONTROL_TIMEOUT_NS UINT64_C(15000000000)
#define MIOS_CODEC_H264 UINT32_C(0x61766331)
#define MIOS_CODEC_HEVC UINT32_C(0x68766331)
#define MIOS_CODEC_PYROWAVE UINT32_C(0x70777631)
#define MIOS_AUDIO_MAGIC UINT32_C(0x3241494d)
#define MIOS_AUDIO_BLOCK_MAGIC UINT32_C(0x3242494d)
#define MIOS_AUDIO_START (UINT64_MAX - UINT64_C(5))
#define MIOS_INPUT_MAGIC UINT32_C(0x3349494d)
#define MIOS_INPUT_TOUCH UINT32_C(1)
#define MIOS_INPUT_KEY UINT32_C(2)
#define MIOS_INPUT_RELEASE UINT32_C(3)
#define MIOS_INPUT_KEEPALIVE UINT32_C(4)
#define MIOS_INPUT_HOME UINT32_C(5)
#define MIOS_INPUT_VERSION UINT32_C(4)
#define MIOS_INPUT_CAP_TOUCH UINT32_C(1)
#define MIOS_INPUT_CAP_KEYBOARD UINT32_C(2)
#define MIOS_INPUT_CAP_HOME UINT32_C(4)
#define MIOS_INPUT_TIMEOUT_NS UINT64_C(10000000000)

typedef struct {
    uint64_t codec, height, fps, bitrate;
} MIOSWireMode;

typedef struct {
    uint32_t version, width, height, maximum_fps, count, reserved;
    MIOSWireMode modes[MIOS_MAX_ENCODER_MODES];
} MIOSWireCapabilities;

static inline bool MIOSModeIsValid(MIOSWireMode mode) {
    return (mode.codec == MIOS_CODEC_H264 || mode.codec == MIOS_CODEC_HEVC || mode.codec == MIOS_CODEC_PYROWAVE) &&
        mode.height >= 2 && mode.height < UINT16_MAX && mode.fps >= 1 && mode.fps <= INT32_MAX &&
        mode.bitrate >= 1 && mode.bitrate <= UINT32_MAX;
}

static inline unsigned MIOSScaledWidth(unsigned width, unsigned height, unsigned outputHeight) {
    return (unsigned)(((uint64_t)width * outputHeight + height / 2) / height);
}

static inline unsigned MIOSCodedDimension(unsigned visible) { return (visible + 1u) & ~1u; }

// Little-endian fixed headers: one Annex B access unit or one PyroWave frame.
// A boundary uses only magic, zero bytes and the next frame sequence.
#pragma pack(push, 1)
typedef struct {
    uint32_t magic, version, point_width, point_height, contacts, capabilities;
} MIOSWireInputFormat;

typedef struct {
    uint32_t magic, type;
    uint64_t sequence;
    uint16_t active, x0, y0, x1, y1, key, down, reserved;
} MIOSWireInput;

typedef struct {
    uint32_t magic, sample_rate, channels, bits_per_sample, frames_per_block, floating_point;
} MIOSWireAudioFormat;

typedef struct {
    uint32_t magic, bytes;
    uint64_t sequence, host_time_ns, sample_position;
} MIOSWireAudioBlock;

static inline bool MIOSAudioFormatIsValid(MIOSWireAudioFormat format) {
    return format.magic == MIOS_AUDIO_MAGIC && format.sample_rate == 48000 && format.channels == 2 &&
        format.bits_per_sample == 32 && format.floating_point == 1 && format.frames_per_block == 512;
}
typedef struct {
    uint32_t magic, bytes;
    uint64_t sequence;
    int64_t presentation_ns;
    uint64_t arrival_ns, encode_start_ns, encode_end_ns;
    uint32_t codec;
    uint16_t width, height;
    uint16_t visible_width, visible_height;
    uint32_t nominal_fps;
    uint64_t transform_flags;
    uint32_t keyframe;
    // CICP colour identifiers and the encoded video_full_range_flag.
    uint8_t color_primaries, transfer_function, ycbcr_matrix, full_range;
} MIOSWireFrame;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(MIOSWireCapabilities) == 4120);
static_assert(sizeof(MIOSWireFrame) == 80);
static_assert(sizeof(MIOSWireInput) == 32 && sizeof(MIOSWireInputFormat) == 24);
static_assert(sizeof(MIOSWireAudioFormat) == 24 && sizeof(MIOSWireAudioBlock) == 32);
#else
_Static_assert(sizeof(MIOSWireCapabilities) == 4120, "Unexpected wire layout");
_Static_assert(sizeof(MIOSWireFrame) == 80, "Unexpected wire layout");
_Static_assert(sizeof(MIOSWireInput) == 32 && sizeof(MIOSWireInputFormat) == 24, "Unexpected input layout");
_Static_assert(sizeof(MIOSWireAudioFormat) == 24 && sizeof(MIOSWireAudioBlock) == 32, "Unexpected audio layout");
#endif
