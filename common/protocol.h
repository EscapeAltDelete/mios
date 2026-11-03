#pragma once
#include <stdint.h>

#define MIOS_FRAME_MAGIC UINT32_C(0x3230494d)
#define MIOS_BOUNDARY_MAGIC UINT32_C(0x324f494d)
#define MIOS_MAX_ACCESS_UNIT (64u * 1024u * 1024u)
#define MIOS_CONSUMER_STOP UINT64_MAX
#define MIOS_CONSUMER_RESOURCES (UINT64_MAX - UINT64_C(1))
#define MIOS_CONSUMER_BITRATE (UINT64_MAX - UINT64_C(2))
#define MIOS_CONSUMER_MODE (UINT64_MAX - UINT64_C(3))
#define MIOS_CONSUMER_CLOCK (UINT64_MAX - UINT64_C(4))
#define MIOS_CONTROL_TIMEOUT_NS UINT64_C(15000000000)

typedef struct {
    uint64_t codec, height, fps, bitrate;
} MIOSWireMode;

// Little-endian fixed headers: frame payload is one Annex B access unit.
// A boundary uses only magic, zero bytes and the next frame sequence.
#pragma pack(push, 1)
typedef struct {
    uint32_t magic, bytes;
    uint64_t sequence;
    int64_t presentation_ns;
    uint64_t arrival_ns, encode_start_ns, encode_end_ns;
    uint32_t codec;
    uint16_t width, height;
    uint64_t transform_flags;
    uint32_t keyframe;
    // CICP colour identifiers and the encoded video_full_range_flag.
    uint8_t color_primaries, transfer_function, ycbcr_matrix, full_range;
} MIOSWireFrame;
#pragma pack(pop)

#ifdef __cplusplus
static_assert(sizeof(MIOSWireFrame) == 72);
#else
_Static_assert(sizeof(MIOSWireFrame) == 72, "Unexpected wire layout");
#endif
