#pragma once
#include "transport.h"
#include "../common/protocol.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <array>

struct AudioDevice { std::wstring id, name; };
struct AudioQueueDepth {
    unsigned endpoint = 0, pending = 0;
    unsigned total() const { return endpoint + pending; }
};
struct AudioGap { uint64_t blocks = 0, samples = 0; AudioQueueDepth discarded; };

class AudioOutput {
    struct Block { std::array<float, 1024> samples{}; unsigned frames = 0, offset = 0, silence = 0; };
    Microsoft::WRL::ComPtr<IAudioClient> client;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render;
    Microsoft::WRL::ComPtr<ISimpleAudioVolume> volume;
    Handle ready;
    std::array<Block, 8> blocks;
    unsigned activeSlots, blockFrames;
    unsigned head = 0, tail = 0;
    uint64_t lastSequence = 0, nextSample = 0;
    bool haveSequence = false, started = false, starved = false;
    unsigned pendingFrames() const;
public:
    uint64_t submittedFrames = 0, discontinuities = 0, emptyBufferObservations = 0;
    unsigned defaultPeriodFrames = 0, bufferFrames = 0;
    REFERENCE_TIME streamLatency = 0;
    static std::vector<AudioDevice> devices();
    AudioOutput(const MIOSWireAudioFormat &, const std::wstring &device, const GUID &session);
    ~AudioOutput();
    AudioOutput(const AudioOutput &) = delete;
    AudioOutput &operator=(const AudioOutput &) = delete;
    HANDLE event() const { return ready.get(); }
    bool available() const { return head - tail < activeSlots; }
    float *buffer();
    AudioGap submit(const MIOSWireAudioBlock &, bool measureDiscard = false);
    void pump(bool expectMore = true);
    AudioQueueDepth queueDepth() const;
    HRESULT playbackClock(IAudioClock **clock) const { return client->GetService(IID_PPV_ARGS(clock)); }
    bool drained();
    void setVolume(float gain, bool muted);
    void stop(AudioQueueDepth *discarded = nullptr);
};
