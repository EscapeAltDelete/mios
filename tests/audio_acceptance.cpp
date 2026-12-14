#include "../windows/audio.h"
#include "../windows/trace.h"
#include <cstdio>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <wrl/implements.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numbers>
#include <span>

using Microsoft::WRL::ComPtr;

static void check(HRESULT status, const char *operation) {
    if (FAILED(status)) {
        char message[256]; std::snprintf(message, sizeof message, "%s: HRESULT 0x%08lx", operation, static_cast<unsigned long>(status));
        throw std::runtime_error(message);
    }
}

struct LoopbackActivation : Microsoft::WRL::RuntimeClass<
    Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>, IActivateAudioInterfaceCompletionHandler, Microsoft::WRL::FtmBase> {
    Handle ready{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation *) override {
        return SetEvent(ready.get()) ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
};

static ComPtr<IAudioClient> openProcessLoopback() {
    AUDIOCLIENT_ACTIVATION_PARAMS settings{};
    settings.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
    settings.ProcessLoopbackParams = {GetCurrentProcessId(), PROCESS_LOOPBACK_MODE_INCLUDE_TARGET_PROCESS_TREE};
    PROPVARIANT params{};
    params.vt = VT_BLOB;
    params.blob = {sizeof settings, reinterpret_cast<BYTE *>(&settings)};
    auto callback = Microsoft::WRL::Make<LoopbackActivation>();
    if (!callback || !callback->ready.get()) throw std::runtime_error("Create process loopback completion event");
    ComPtr<IActivateAudioInterfaceAsyncOperation> activation;
    check(ActivateAudioInterfaceAsync(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &params, callback.Get(), &activation),
        "Activate process-only loopback");
    if (WaitForSingleObject(callback->ready.get(), 3000) != WAIT_OBJECT_0) throw std::runtime_error("Process loopback activation timed out");
    HRESULT result = E_FAIL;
    ComPtr<IUnknown> instance;
    check(activation->GetActivateResult(&result, &instance), "Read process loopback activation");
    check(result, "Open process-only audio capture");
    ComPtr<IAudioClient> capture;
    check(instance.As(&capture), "Read process loopback audio client");
    return capture;
}

static ComPtr<IMMDevice> testEndpoint() {
    ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "Open test endpoint");
    check(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device), "Read test render endpoint");
    return device;
}

static ComPtr<IAudioSessionManager> testSessionManager(IMMDevice *device) {
    ComPtr<IAudioSessionManager> manager;
    check(device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(manager.GetAddressOf())), "Open test audio session");
    return manager;
}

static void verifyVolume(IMMDevice *device, AudioOutput &output, const GUID &session, const MIOSWireAudioFormat &format) {
    auto manager = testSessionManager(device);
    ComPtr<ISimpleAudioVolume> volume;
    check(manager->GetSimpleAudioVolume(&session, 0, &volume), "Read mios session volume");
    GUID otherSession{};
    check(CoCreateGuid(&otherSession), "Create second audio session");
    AudioOutput other(format, L"", otherSession);
    other.setVolume(.64f, false);
    output.setVolume(.37f, true);
    float gain = 0; BOOL muted = FALSE;
    check(volume->GetMasterVolume(&gain), "Read back stream gain"); check(volume->GetMute(&muted), "Read back stream mute");
    if (std::abs(gain - .37f) > .0001f || !muted) throw std::runtime_error("Native stream volume/mute readback differs");
    check(manager->GetSimpleAudioVolume(&otherSession, 0, volume.ReleaseAndGetAddressOf()), "Read second session volume");
    check(volume->GetMasterVolume(&gain), "Read second stream gain");
    check(volume->GetMute(&muted), "Read second stream mute");
    if (std::abs(gain - .64f) > .0001f || muted) throw std::runtime_error("Audio settings leaked between streams");
    output.setVolume(1, false);
}

static void measureReset() {
    auto device = testEndpoint();
    LPWSTR rawId = nullptr;
    check(device->GetId(&rawId), "Read test endpoint ID");
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> id(rawId, CoTaskMemFree);
    GUID session{};
    check(CoCreateGuid(&session), "Create muted reset probe session");
    MIOSWireAudioFormat format{MIOS_AUDIO_MAGIC, 48000, 2, 32, 512, 1};
    AudioOutput output(format, id.get(), session);
    output.setVolume(0, true);
    ComPtr<ISimpleAudioVolume> volume;
    check(testSessionManager(device.Get())->GetSimpleAudioVolume(&session, 0, &volume), "Open reset probe volume");
    float gain = 1; BOOL muted = FALSE;
    check(volume->GetMasterVolume(&gain), "Read back reset probe gain");
    check(volume->GetMute(&muted), "Read back reset probe mute");
    if (gain != 0 || !muted) throw std::runtime_error("Reset probe requires mute and zero gain");
    AudioGap gap;
    for (uint64_t sequence : {0ull, 1ull, 2ull, 4ull}) {
        std::fill_n(output.buffer(), 1024, 0.0f);
        MIOSWireAudioBlock block{MIOS_AUDIO_BLOCK_MAGIC, 4096, sequence, 0, sequence * 512};
        gap = output.submit(block, true);
    }
    if (gap.blocks != 1 || gap.samples != 512 || output.discontinuities != 1 || gap.discarded.total() > 1536)
        throw std::runtime_error("Reset probe counted an unexpected discontinuity");
    printf("muted=1 gain=0 missing_frames=%llu discarded_endpoint_frames=%u discarded_pending_frames=%u endpoint_capacity_frames=%u\n",
        static_cast<unsigned long long>(gap.samples), gap.discarded.endpoint, gap.discarded.pending, output.bufferFrames);
    output.stop();
}

static constexpr unsigned captureRate = 44100;
static constexpr float loopbackGain = .02f;
static constexpr float gapLoopbackGain = .005f;
static constexpr std::array<unsigned, 2> frequencies{440, 660};

static std::array<double, 4> validateTones(std::span<const float> recording, size_t expectedFrames, unsigned rate = captureRate) {
    size_t first = 0, end = recording.size() / 2;
    auto active = [&](size_t i) { return std::abs(recording[2 * i]) > .02f || std::abs(recording[2 * i + 1]) > .02f; };
    while (first < end && !active(first)) ++first;
    while (first < end && !active(end - 1)) --end;
    size_t frames = end - first, tolerance = rate * 8 / 1000;
    for (size_t i = first, silent = 0; i < end; ++i) {
        silent = active(i) ? 0 : silent + 1;
        if (silent >= (rate * 3 + 999) / 1000)
            throw std::runtime_error("Loopback playback contains a signal gap of at least 3 ms");
    }
    const size_t window = rate / 20;
    const double windowSize = static_cast<double>(window);
    if (frames < window || frames + tolerance < expectedFrames || frames > expectedFrames + tolerance)
        throw std::runtime_error("Loopback tone duration differs from the fixture (observed " + std::to_string(frames) +
            " frames, expected " + std::to_string(expectedFrames) + ")");
    std::array<double, 4> amplitudes{};
    size_t windows = 0;
    for (size_t block = first;; block += window / 2) {
        block = (std::min)(block, end - window);
        for (unsigned channel = 0; channel < 2; ++channel) {
            std::array<double, 2> sine{}, cosine{};
            double energy = 0;
            for (size_t i = 0; i < window; ++i) {
                double value = recording[(block + i) * 2 + channel];
                energy += value * value;
                for (unsigned tone = 0; tone < 2; ++tone) {
                    double phase = 2 * std::numbers::pi * frequencies[tone] * static_cast<double>(i) / rate;
                    sine[tone] += value * std::sin(phase); cosine[tone] += value * std::cos(phase);
                }
            }
            double wanted = 2 * std::hypot(sine[channel], cosine[channel]) / windowSize;
            double leakage = 2 * std::hypot(sine[1 - channel], cosine[1 - channel]) / windowSize;
            double residual = energy / windowSize - (wanted * wanted + leakage * leakage) / 2;
            if (!std::isfinite(residual) || std::abs(wanted - .25) > .035 || leakage > .018 || residual > .03 * .03)
                throw std::runtime_error("Loopback tone differs from the fixture, amplitude " + std::to_string(wanted) +
                    ", leakage " + std::to_string(leakage) + ", residual power " + std::to_string(residual));
            amplitudes[channel * 2 + channel] += wanted;
            amplitudes[channel * 2 + 1 - channel] += leakage;
        }
        ++windows;
        if (block + window == end) break;
    }
    for (auto &amplitude : amplitudes) amplitude /= static_cast<double>(windows);
    return amplitudes;
}

static void checkFidelityContract() {
    constexpr size_t frames = captureRate / 2, pad = captureRate / 100;
    std::vector<float> good(2 * (frames + 2 * pad));
    for (size_t i = 0; i < frames; ++i)
        for (unsigned channel = 0; channel < 2; ++channel)
            good[(pad + i) * 2 + channel] = .25f * static_cast<float>(
                std::sin(2 * std::numbers::pi * frequencies[channel] * static_cast<double>(i) / captureRate));
    validateTones(good, frames);
    for (unsigned defect = 0; defect < 4; ++defect) {
        auto bad = good;
        for (size_t i = pad; i < pad + frames; ++i) {
            if (defect == 0) std::swap(bad[2 * i], bad[2 * i + 1]);
            if (defect == 1) bad[2 * i] *= .6f;
            if (defect == 2 && i >= pad + frames / 2 && i < pad + frames / 2 + captureRate / 200)
                bad[2 * i] = bad[2 * i + 1] = 0;
            if (defect == 3 && i >= pad + frames - captureRate / 50) bad[2 * i] = bad[2 * i + 1] = 0;
        }
        try { validateTones(bad, frames); } catch (const std::runtime_error &) { continue; }
        throw std::runtime_error("Loopback fidelity validator accepted damaged audio");
    }
}

int wmain(int argc, wchar_t **argv) {
    bool apartment = false;
    try {
        if (argc == 2 && std::wstring(argv[1]) == L"--self-test") {
            MIOSWireAudioFormat format{MIOS_AUDIO_MAGIC, 48000, 2, 32, 512, 1};
            if (!MIOSAudioFormatIsValid(format)) throw std::runtime_error("Valid audio format rejected");
            for (unsigned i = 0; i < 6; ++i) {
                auto invalid = format;
                switch (i) {
                    case 0: invalid.magic = 0; break;
                    case 1: invalid.sample_rate = 0; break;
                    case 2: invalid.channels = 32; break;
                    case 3: invalid.bits_per_sample = 16; break;
                    case 4: invalid.frames_per_block = UINT32_MAX; break;
                    case 5: invalid.floating_point = 0; break;
                }
                if (MIOSAudioFormatIsValid(invalid)) throw std::runtime_error("Invalid audio format accepted");
            }
            checkFidelityContract();
            puts("Audio format and full-recording fidelity contracts passed"); return 0;
        }
        bool resetProbe = argc == 2 && std::wstring_view(argv[1]) == L"--reset-probe";
        std::wstring mode = argc == 4 ? argv[3] : L"";
        const unsigned loopbackRate = mode == L"--gap-loopback-48k" ? 48000 : captureRate;
        bool gapLoopback = mode == L"--gap-loopback" || mode == L"--gap-loopback-48k";
        bool gapRender = mode == L"--gap-render";
        bool gapProbe = gapLoopback || gapRender;
        unsigned startupBlocks = mode == L"--single-block-loopback" ? 1u :
            mode == L"--paced-loopback" || mode == L"--late-loopback" || gapProbe ? 3u : 0u;
        bool paced = startupBlocks != 0;
        bool loopback = mode == L"--loopback" || (paced && !gapRender);
        if (argc != 3 && !loopback && !gapRender && !resetProbe)
            throw std::runtime_error("Use --reset-probe or pass stream-file report-json [--loopback | --single-block-loopback | --paced-loopback | --late-loopback | --gap-loopback | --gap-loopback-48k | --gap-render]");
        HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("Initialize audio COM apartment failed");
        apartment = true;
        if (resetProbe) { measureReset(); CoUninitialize(); return 0; }
        {
            std::ifstream source(argv[1], std::ios::binary);
            auto read = [&](void *data, size_t bytes) {
                source.read(static_cast<char *>(data), static_cast<std::streamsize>(bytes));
                if (!source) throw std::runtime_error("Truncated audio input");
            };
            MIOSWireAudioFormat format{}; read(&format, sizeof format);
            GUID session{};
            check(CoCreateGuid(&session), "Create audio session");
            AudioOutput output(format, L"", session); output.setVolume(gapRender ? 0.f : 1.f, gapRender);
            ComPtr<IAudioClient> capture; ComPtr<IAudioCaptureClient> samples;
            ComPtr<IAudioClock> playbackClock;
            uint64_t playbackFrequency = 0;
            if (gapProbe) {
                check(output.playbackClock(&playbackClock), "Open playback clock for gap measurement");
                check(playbackClock->GetFrequency(&playbackFrequency), "Read playback clock frequency");
            }
            std::vector<std::array<uint64_t, 4>> captureTiming;
            std::vector<std::array<uint64_t, 8>> renderTiming;
            Handle captured, delivery;
            unsigned captureDiscontinuities = 0;
            UINT32 sharedDefault = 0, sharedFundamental = 0, sharedMin = 0, sharedMax = 0;
            HRESULT sharedPeriodStatus = E_NOINTERFACE;
            uint64_t capturePackets = 0;
            REFERENCE_TIME capturePeriod = 0;
            const auto defaultPeriodFrames = output.defaultPeriodFrames();
            std::vector<float> recording;
            float gain = gapLoopback ? gapLoopbackGain : loopbackGain;
            if (loopback) {
                auto device = testEndpoint();
                verifyVolume(device.Get(), output, session, format);
                output.setVolume(gain, false);
                ComPtr<IAudioClient3> engine;
                sharedPeriodStatus = device->Activate(__uuidof(IAudioClient3), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(engine.GetAddressOf()));
                if (SUCCEEDED(sharedPeriodStatus)) {
                    WAVEFORMATEXTENSIBLE playback{};
                    playback.Format = {WAVE_FORMAT_EXTENSIBLE, 2, 48000, 48000 * 8, 8, 32, 22};
                    playback.Samples.wValidBitsPerSample = 32;
                    playback.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
                    playback.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
                    sharedPeriodStatus = engine->GetSharedModeEnginePeriod(&playback.Format, &sharedDefault, &sharedFundamental, &sharedMin, &sharedMax);
                }
                capture = openProcessLoopback();
                WAVEFORMATEX pcm{WAVE_FORMAT_PCM, 2, loopbackRate, loopbackRate * 4, 4, 16, 0};
                check(capture->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 0, 0, &pcm, nullptr), "Initialize process-only stereo loopback");
                capturePeriod = static_cast<REFERENCE_TIME>(defaultPeriodFrames) * 10000000 / 48000;
                captured.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
                if (!captured.get()) throw std::runtime_error("Create loopback event failed");
                check(capture->SetEventHandle(captured.get()), "Set loopback event");
                check(capture->GetService(IID_PPV_ARGS(&samples)), "Open loopback buffers");
                recording.reserve(static_cast<size_t>(loopbackRate) * 4);
                check(capture->Start(), "Start loopback capture");
            }
            if (paced) {
                delivery.reset(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS));
                if (!delivery.get()) throw std::runtime_error("Create fixture delivery timer failed");
            }
            auto record = [&] {
                if (!loopback) return;
                UINT32 count = 0; check(samples->GetNextPacketSize(&count), "Read loopback packet size");
                while (count) {
                    BYTE *data = nullptr; DWORD flags = 0;
                    uint64_t position = 0, qpc = 0;
                    check(samples->GetBuffer(&data, &count, &flags, &position, &qpc), "Acquire loopback samples");
                    if (gapLoopback) captureTiming.push_back({position, qpc, count, flags});
                    bool tooLong = recording.size() + static_cast<size_t>(count) * 2 > static_cast<size_t>(loopbackRate) * 4;
                    if (!tooLong) {
                        size_t offset = recording.size(); recording.resize(offset + static_cast<size_t>(count) * 2);
                        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                            const auto *pcm = reinterpret_cast<const int16_t *>(data);
                            for (size_t i = 0; i < static_cast<size_t>(count) * 2; ++i) recording[offset + i] = pcm[i] / (32768.0f * gain);
                        }
                    }
                    if (capturePackets++ && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)) ++captureDiscontinuities;
                    check(samples->ReleaseBuffer(count), "Release loopback samples");
                    if (tooLong) throw std::runtime_error("Loopback fixture exceeds its bounded two-second capacity");
                    check(samples->GetNextPacketSize(&count), "Read next loopback packet size");
                }
            };
            auto sampleRender = [&](uint64_t time, AudioQueueDepth depth, uint64_t sequence) {
                if (!gapProbe) return;
                uint64_t position = 0, qpc = 0;
                auto result = playbackClock->GetPosition(&position, &qpc);
                check(result, "Read diagnostic playback progress");
                renderTiming.push_back({time, sequence, depth.endpoint, depth.pending,
                    position, result == S_OK ? qpc : 0, output.submittedFrames, output.emptyBufferObservations});
            };
            auto wait = [&](bool waitingForDelivery = false) {
                HANDLE events[] = {output.event(), loopback ? captured.get() : delivery.get(), delivery.get()};
                DWORD deliveryIndex = loopback ? 2 : 1;
                DWORD signaled = WaitForMultipleObjects(waitingForDelivery ? deliveryIndex + 1 : deliveryIndex, events, FALSE, 2000);
                if (signaled == WAIT_OBJECT_0) {
                    if (gapProbe) sampleRender(clockNS(), output.queueDepth(), UINT64_MAX);
                    output.pump(waitingForDelivery);
                }
                else if (loopback && signaled == WAIT_OBJECT_0 + 1) record();
                else if (waitingForDelivery && signaled == WAIT_OBJECT_0 + deliveryIndex) return true;
                else throw std::runtime_error("Audio endpoint stopped signaling");
                return false;
            };
            if (loopback) {
                if (WaitForSingleObject(captured.get(), 1000) != WAIT_OBJECT_0)
                    throw std::runtime_error("Process loopback did not signal before playback");
                record();
            }
            using Clock = std::chrono::steady_clock;
            auto start = Clock::now();
            uint64_t blocks = 0, fixtureFrames = 0;
            std::vector<std::array<uint64_t, 4>> gapEvents;
            std::vector<unsigned> queueDepths;
            while (source.peek() != EOF) {
                MIOSWireAudioBlock block{}; read(&block, sizeof block);
                if (block.bytes > format.frames_per_block * 8 || !block.bytes || block.bytes % 8) throw std::runtime_error("Invalid audio payload length");
                if (paced && block.bytes != format.frames_per_block * 8) throw std::runtime_error("Paced fixture requires full audio blocks");
                if (paced && blocks >= startupBlocks) {
                    uint64_t scheduledFrames = (gapProbe ? block.sample_position : fixtureFrames) -
                        (startupBlocks - 1) * format.frames_per_block;
                    auto jitter = std::chrono::milliseconds(blocks % 13 == 0 ? 6 : static_cast<int>(blocks % 3));
                    if (mode == L"--late-loopback" && blocks == 40) jitter += std::chrono::milliseconds(65);
                    auto due = start + std::chrono::nanoseconds(static_cast<int64_t>(scheduledFrames * 1000000000 / format.sample_rate +
                        (gapProbe ? block.host_time_ns : 0))) + jitter;
                    auto until = std::chrono::duration_cast<std::chrono::nanoseconds>(due - Clock::now()).count();
                    if (until > 0) {
                        LARGE_INTEGER delay; delay.QuadPart = -((until + 99) / 100);
                        if (!SetWaitableTimer(delivery.get(), &delay, 0, nullptr, nullptr, FALSE))
                            throw std::runtime_error("Schedule fixture delivery failed");
                        while (!wait(true)) {}
                    }
                }
                while (!output.available()) {
                    wait();
                }
                read(output.buffer(), block.bytes);
                uint64_t before = 0, after = 0;
                if (playbackClock) check(playbackClock->GetPosition(&before, nullptr), "Read playback position before submit");
                if (gapProbe) sampleRender(clockNS(), output.queueDepth(), block.sequence);
                auto gap = output.submit(block, gapProbe);
                if (playbackClock) {
                    check(playbackClock->GetPosition(&after, nullptr), "Read playback position after submit");
                    if (gap.blocks || gap.samples)
                        gapEvents.push_back({gap.samples, gap.discarded.total(), before, after});
                    queueDepths.push_back(output.queueDepth().total());
                }
                ++blocks; fixtureFrames += block.bytes / 8; record();
            }
            while (!output.drained()) wait();
            if (loopback) {
                uint64_t end = GetTickCount64() + static_cast<uint64_t>((capturePeriod * 4 + 9999) / 10000);
                do {
                    if (WaitForSingleObject(captured.get(), 1000) != WAIT_OBJECT_0) throw std::runtime_error("Loopback tail did not arrive");
                    record();
                } while (GetTickCount64() < end);
                check(capture->Stop(), "Stop loopback capture"); record();
            }
            output.stop();
            std::array<double, 4> tones{};
            std::vector<size_t> gapRuns;
            std::vector<size_t> failedWindows;
            std::array<double, 4> gapTones{};
            bool gapFidelity = false;
            size_t finalRunStart = 0;
            if (gapLoopback) {
                // A tone can cross zero, but it cannot remain there for 3 ms.
                size_t startFrame = 0, lastActive = 0;
                for (size_t frame = 0; frame < recording.size() / 2; ++frame) {
                    if (std::abs(recording[frame * 2]) <= .03f && std::abs(recording[frame * 2 + 1]) <= .03f) continue;
                    if (gapRuns.empty() || frame - lastActive >= loopbackRate * 3 / 1000) {
                        if (!gapRuns.empty()) {
                            gapRuns.back() = lastActive + 1 - startFrame;
                            gapRuns.push_back(frame - lastActive - 1);
                        }
                        startFrame = frame;
                        gapRuns.push_back(0);
                    }
                    lastActive = frame;
                }
                if (gapRuns.empty()) throw std::runtime_error("No synthetic tone reached the loopback");
                gapRuns.back() = lastActive + 1 - startFrame;
                finalRunStart = startFrame;
                auto tail = std::span<const float>(recording).subspan(startFrame * 2, gapRuns.back() * 2);
                try {
                    gapTones = validateTones(tail, gapRuns.back(), loopbackRate);
                    gapFidelity = true;
                } catch (const std::runtime_error &error) {
                    std::fprintf(stderr, "%s\n", error.what());
                }
                const size_t window = loopbackRate * 6 / 100, step = loopbackRate / 100;
                for (size_t frame = 0; frame + window <= gapRuns.back(); frame += step) {
                    try {
                        validateTones(tail.subspan(frame * 2, window * 2), window, loopbackRate);
                    } catch (const std::runtime_error &) {
                        failedWindows.push_back(frame / step * 10);
                    }
                }
            } else if (loopback) {
                if (captureDiscontinuities || output.discontinuities || output.submittedFrames != fixtureFrames)
                    throw std::runtime_error("Loopback capture or playback sequence is discontinuous");
                tones = validateTones(recording, static_cast<size_t>((fixtureFrames * captureRate + format.sample_rate / 2) / format.sample_rate));
            }
            std::ofstream report(argv[2]);
            report << "{\"blocks\":" << blocks << ",\"submitted_frames\":" << output.submittedFrames
                << ",\"discontinuities\":" << output.discontinuities << ",\"empty_buffer_observations\":" << output.emptyBufferObservations
                << ",\"device_default_period_frames\":" << defaultPeriodFrames << ",\"buffer_capacity_frames\":" << output.bufferFrames
                << ",\"reported_stream_latency_100ns\":" << output.streamLatency();
            if (loopback) report << ",\"volume_mute_native_readback_verified\":true,\"loopback_sample_rate\":" << loopbackRate
                << ",\"loopback_frames\":" << recording.size() / 2 << ",\"loopback_discontinuities\":" << captureDiscontinuities
                << ",\"playback_gain\":" << gain << ",\"paced_delivery\":" << (paced ? "true" : "false")
                << ",\"initial_burst_blocks\":" << startupBlocks
                << ",\"shared_period_query_hresult\":" << sharedPeriodStatus << ",\"shared_default_frames\":" << sharedDefault
                << ",\"shared_fundamental_frames\":" << sharedFundamental << ",\"shared_min_frames\":" << sharedMin
                << ",\"shared_max_frames\":" << sharedMax
                << ",\"loopback_tone_amplitudes_left440_left660_right440_right660\":[" << tones[0] << ',' << tones[1] << ',' << tones[2] << ',' << tones[3] << ']';
            if (gapProbe) {
                report << ",\"fixture_frames\":" << fixtureFrames << ",\"gap_events\":[";
                for (size_t i = 0; i < gapEvents.size(); ++i) {
                    const auto &event = gapEvents[i];
                    report << (i ? "," : "") << '[' << event[0] << ',' << event[1] << ',' << event[2] << ',' << event[3] << ']';
                }
                report << "],\"loopback_runs\":[";
                for (size_t i = 0; i < gapRuns.size(); ++i) report << (i ? "," : "") << gapRuns[i];
                report << "],\"queue_frames\":[";
                for (size_t i = 0; i < queueDepths.size(); ++i) report << (i ? "," : "") << queueDepths[i];
                report << "],\"failed_tone_windows_ms_from_final_run\":[";
                for (size_t i = 0; i < failedWindows.size(); ++i) report << (i ? "," : "") << failedWindows[i];
                report << "],\"final_tone_fidelity\":" << (gapFidelity ? "true" : "false")
                    << ",\"final_loopback_tones\":[" << gapTones[0] << ',' << gapTones[1] << ',' << gapTones[2] << ',' << gapTones[3] << ']';
                report << ",\"playback_frequency\":" << playbackFrequency << ",\"final_run_start_frame\":" << finalRunStart;
                auto writeTiming = [&](const char *name, const auto &events) {
                    report << ",\"" << name << "\":[";
                    for (size_t i = 0; i < events.size(); ++i) {
                        report << (i ? "," : "") << '[';
                        for (size_t field = 0; field < events[i].size(); ++field)
                            report << (field ? "," : "") << events[i][field];
                        report << ']';
                    }
                    report << ']';
                };
                writeTiming("render_ns_sequence_padding_pending_position_qpc_submitted_empty", renderTiming);
                writeTiming("capture_position_qpc_frames_flags", captureTiming);
            }
            report << "}";
            if (!report) throw std::runtime_error("Write audio report failed");
        }
        CoUninitialize(); return 0;
    } catch (const std::exception &error) {
        if (apartment) CoUninitialize();
        std::fprintf(stderr, "%s\n", error.what()); return 1;
    }
}
