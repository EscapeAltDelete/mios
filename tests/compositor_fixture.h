#pragma once
#include <stdatomic.h>
#include <stdint.h>
#include <time.h>

#define FIXTURE_PATH "/var/tmp/mios-compositor-trial/frames"
enum { FixtureSize = 1024, FixtureColumns = 8, FixtureRows = 6 };

typedef struct {
    _Atomic uint64_t gpuEnd, presented;
} FixtureFrame;

typedef struct {
    _Atomic uint64_t active;
    _Atomic uint32_t nonce;
    FixtureFrame frames[FixtureSize];
} FixtureData;

static inline uint64_t fixtureNow(void) {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
