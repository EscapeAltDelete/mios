#include "audio.h"
#include <functiondiscoverykeys_devpkey.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <stdexcept>

using Microsoft::WRL::ComPtr;

static void audioCheck(HRESULT result, const char *operation) {
    if (FAILED(result)) {
        char message[256]; std::snprintf(message, sizeof message, "%s: HRESULT 0x%08lx", operation, static_cast<unsigned long>(result));
        throw std::runtime_error(message);
    }
}

std::vector<AudioDevice> AudioOutput::devices() {
    ComPtr<IMMDeviceEnumerator> enumerator;
    audioCheck(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "Enumerate audio endpoints");
    ComPtr<IMMDeviceCollection> collection;
    audioCheck(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection), "List playback devices");
    UINT count = 0; audioCheck(collection->GetCount(&count), "Count playback devices");
    std::vector<AudioDevice> result;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> device; audioCheck(collection->Item(i, &device), "Read playback device");
        LPWSTR id = nullptr; audioCheck(device->GetId(&id), "Read playback endpoint ID");
        AudioDevice item; item.id = id; CoTaskMemFree(id);
        ComPtr<IPropertyStore> properties; audioCheck(device->OpenPropertyStore(STGM_READ, &properties), "Read playback endpoint properties");
        PROPVARIANT name{}; HRESULT status = properties->GetValue(PKEY_Device_FriendlyName, &name);
        if (SUCCEEDED(status) && name.vt == VT_LPWSTR && name.pwszVal) item.name = name.pwszVal;
        PropVariantClear(&name); audioCheck(status, "Read playback endpoint name");
        if (item.name.empty()) throw std::runtime_error("Playback endpoint has no usable name");
        result.push_back(std::move(item));
    }
    return result;
}

AudioOutput::AudioOutput(const MIOSWireAudioFormat &format, const std::wstring &id, const GUID &session) {
    if (!MIOSAudioFormatIsValid(format)) throw std::runtime_error("Unsupported system audio format");
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    audioCheck(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "Open audio endpoints");
    audioCheck(id.empty() ? enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device) : enumerator->GetDevice(id.c_str(), &device), "Open selected playback device");
    audioCheck(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(client.GetAddressOf())), "Activate native audio playback");
    WAVEFORMATEXTENSIBLE wave{};
    wave.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, 48000 * 8, 8, 32, 22};
    wave.Samples.wValidBitsPerSample = 32;
    wave.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
    wave.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    REFERENCE_TIME period = 0;
    audioCheck(client->GetDevicePeriod(&period, nullptr), "Query native audio period");
    defaultPeriodFrames = static_cast<unsigned>((period * 48000 + 9999999) / 10000000);
    audioCheck(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_NOPERSIST |
        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY, 0, 0, &wave.Format, &session), "Initialize event-driven playback");
    ready.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!ready.get()) throw std::runtime_error("Create audio playback event failed");
    audioCheck(client->SetEventHandle(ready.get()), "Set audio playback event");
    audioCheck(client->GetBufferSize(&bufferFrames), "Read native audio buffer capacity");
    audioCheck(client->GetStreamLatency(&streamLatency), "Read native audio stream latency");
    audioCheck(client->GetService(IID_PPV_ARGS(&render)), "Open native audio render buffer");
    audioCheck(client->GetService(IID_PPV_ARGS(&volume)), "Open stream volume control");
}

AudioOutput::~AudioOutput() { if (started) client->Stop(); }

float *AudioOutput::buffer() {
    if (!available()) throw std::runtime_error("Audio playback queue exceeded its bounded capacity");
    return blocks[head % blocks.size()].samples.data();
}

AudioGap AudioOutput::submit(const MIOSWireAudioBlock &wire, bool measureDiscard) {
    if (!available() || wire.magic != MIOS_AUDIO_BLOCK_MAGIC || !wire.bytes || wire.bytes > sizeof blocks[0].samples || wire.bytes % 8 ||
        wire.sample_position > UINT64_MAX - wire.bytes / 8)
        throw std::runtime_error("Invalid system audio block");
    if (haveSequence && (wire.sequence <= lastSequence || wire.sample_position < nextSample))
        throw std::runtime_error("System audio moved backwards");
    AudioGap gap;
    if (haveSequence) {
        gap.blocks = wire.sequence - lastSequence - 1;
        gap.samples = wire.sample_position - nextSample;
    }
    unsigned silence = 0;
    if (gap.blocks || gap.samples) {
        ++discontinuities;
        const unsigned blockFrames = static_cast<unsigned>(blocks[0].samples.size() / 2);
        const bool singleBlockGap = gap.blocks == 1 && gap.samples == blockFrames;
        const auto depth = singleBlockGap ? queueDepth() : AudioQueueDepth{};
        if (singleBlockGap && depth.total() <= bufferFrames + blockFrames) {
            // With no earlier PCM queued, the endpoint can already be playing the gap as underrun silence.
            if (depth.total()) silence = blockFrames;
        } else {
            stop(measureDiscard ? &gap.discarded : nullptr); tail = head;
            primingAfterReset = gap.samples > blockFrames;
        }
    }
    Block &block = blocks[head % blocks.size()]; block.frames = wire.bytes / 8; block.offset = 0; block.silence = silence;
    lastSequence = wire.sequence; nextSample = wire.sample_position + block.frames; haveSequence = true;
    ++head; pump();
    return gap;
}

void AudioOutput::pump(bool expectMore) {
    if (primingAfterReset && expectMore && pendingFrames() < (std::min)(bufferFrames, 2 * defaultPeriodFrames)) return;
    primingAfterReset = false;
    UINT32 padding = 0; audioCheck(client->GetCurrentPadding(&padding), "Read audio playback padding");
    if (!padding && started && expectMore) { if (!starved) ++emptyBufferObservations; starved = true; }
    if (padding == bufferFrames || tail == head) return;
    unsigned frames = (std::min)(bufferFrames - padding, pendingFrames());
    BYTE *destination = nullptr;
    audioCheck(render->GetBuffer(frames, &destination), "Acquire audio playback buffer");
    BYTE *cursor = destination;
    DWORD flags = AUDCLNT_BUFFERFLAGS_SILENT;
    for (unsigned remaining = frames; remaining;) {
        Block &block = blocks[tail % blocks.size()];
        if (block.silence) {
            unsigned count = (std::min)(remaining, block.silence);
            if (!flags) std::memset(cursor, 0, count * 8);
            cursor += count * 8;
            block.silence -= count; remaining -= count;
            continue;
        }
        if (flags && cursor != destination) std::memset(destination, 0, static_cast<size_t>(cursor - destination));
        flags = 0;
        unsigned count = (std::min)(remaining, block.frames - block.offset);
        std::memcpy(cursor, block.samples.data() + block.offset * 2, count * 8);
        cursor += count * 8;
        block.offset += count; remaining -= count;
        if (block.offset == block.frames) ++tail;
    }
    audioCheck(render->ReleaseBuffer(frames, flags), "Submit audio playback samples");
    submittedFrames += frames; starved = false;
    if (!started) { audioCheck(client->Start(), "Start audio playback"); started = true; }
}

unsigned AudioOutput::pendingFrames() const {
    unsigned frames = 0;
    for (unsigned i = tail; i != head; ++i) {
        const auto &block = blocks[i % blocks.size()];
        frames += block.silence + block.frames - block.offset;
    }
    return frames;
}

AudioQueueDepth AudioOutput::queueDepth() const {
    UINT32 padding = 0;
    audioCheck(client->GetCurrentPadding(&padding), "Read audio playback padding");
    return {padding, pendingFrames()};
}

bool AudioOutput::drained() {
    pump(false);
    return queueDepth().total() == 0;
}

void AudioOutput::setVolume(float gain, bool muted) {
    if (!std::isfinite(gain) || gain < 0 || gain > 1) throw std::runtime_error("Invalid audio volume");
    audioCheck(volume->SetMasterVolume(gain, nullptr), "Set mios audio volume");
    audioCheck(volume->SetMute(muted, nullptr), "Set mios audio mute");
}

void AudioOutput::stop(AudioQueueDepth *discarded) {
    if (started) { audioCheck(client->Stop(), "Stop audio playback"); started = false; }
    if (discarded) *discarded = queueDepth();
    audioCheck(client->Reset(), "Release queued playback samples");
    starved = false;
    primingAfterReset = false;
}
