#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#define FIXTURE_ACTIVE "com.escapealtdelete.mios.marker.active"
#define FIXTURE_NONCE "com.escapealtdelete.mios.marker.nonce"
#define FIXTURE_GPU "com.escapealtdelete.mios.marker.gpu"
#define FIXTURE_PRESENT "com.escapealtdelete.mios.marker.present"
#define FIXTURE_CLOCK_MASK ((UINT64_C(1)<<52)-1)
enum { FixtureSize = 1024, FixtureColumns = 8, FixtureRows = 6 };

typedef struct {
    _Atomic uint64_t gpuEnd, presented;
} FixtureFrame;

typedef struct {
    _Atomic uint64_t active;
    _Atomic uint32_t nonce;
    FixtureFrame frames[FixtureSize];
} FixtureData;

static inline uint32_t fixtureChecksum(uint32_t number,uint32_t nonce) {
    uint32_t mixed=number^(nonce*0x9e3779b9u);
    mixed=(mixed^(mixed>>16))*0x7feb352du;
    return (mixed^(mixed>>15))&65535u;
}

static inline uint64_t fixtureNow(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
