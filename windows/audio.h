#pragma once
#include "transport.h"
#include "../common/protocol.h"
#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>
#include <array>

struct AudioDevice { std::wstring id, name; };

class AudioOutput {
    struct Block { MIOSWireAudioBlock wire{}; std::array<float, 1024> samples{}; unsigned offset = 0; };
    Microsoft::WRL::ComPtr<IAudioClient> client;
    Microsoft::WRL::ComPtr<IAudioRenderClient> render;
    Microsoft::WRL::ComPtr<ISimpleAudioVolume> volume;
    Handle ready;
    std::array<Block, 4> blocks;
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
    bool available() const { return head - tail < blocks.size(); }
    float *buffer();
    std::pair<uint64_t, uint64_t> submit(const MIOSWireAudioBlock &);
    void pump(bool expectMore = true);
    unsigned queuedFrames() const;
    HRESULT playbackClock(IAudioClock **clock) const { return client->GetService(IID_PPV_ARGS(clock)); }
    bool drained();
    void setVolume(float gain, bool muted);
    void stop();
};
