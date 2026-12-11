#include "../windows/audio.h"
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>
#include <audiopolicy.h>
#include <audioclientactivationparams.h>
#include <wrl/implements.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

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

static void verifyVolume(IMMDevice *device, AudioOutput &output, const GUID &session, const MIOSWireAudioFormat &format) {
    ComPtr<IAudioSessionManager> manager; ComPtr<ISimpleAudioVolume> volume;
    check(device->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(manager.GetAddressOf())), "Open test audio session");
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
            puts("Audio format contracts passed"); return 0;
        }
        bool loopback = argc == 4 && std::wstring(argv[3]) == L"--loopback";
        if (argc != 3 && !loopback) throw std::runtime_error("Usage: mios-audio-test stream-file report-json [--loopback]");
        HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(initialized)) throw std::runtime_error("Initialize audio COM apartment failed");
        apartment = true;
        {
            std::ifstream source(argv[1], std::ios::binary);
            auto read = [&](void *data, size_t bytes) {
                source.read(static_cast<char *>(data), static_cast<std::streamsize>(bytes));
                if (!source) throw std::runtime_error("Truncated audio input");
            };
            MIOSWireAudioFormat format{}; read(&format, sizeof format);
            GUID session{};
            check(CoCreateGuid(&session), "Create audio session");
            AudioOutput output(format, L"", session); output.setVolume(1, false);
            ComPtr<IAudioClient> capture; ComPtr<IAudioCaptureClient> samples;
            Handle captured;
            constexpr unsigned captureRate = 44100;
            unsigned captureDiscontinuities = 0;
            UINT32 sharedDefault = 0, sharedFundamental = 0, sharedMin = 0, sharedMax = 0;
            HRESULT sharedPeriodStatus = E_NOINTERFACE;
            uint64_t capturePackets = 0;
            REFERENCE_TIME capturePeriod = 0;
            std::vector<float> recording;
            if (loopback) {
                ComPtr<IMMDeviceEnumerator> enumerator; ComPtr<IMMDevice> device;
                check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)), "Open loopback endpoint");
                check(enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &device), "Read loopback render endpoint");
                verifyVolume(device.Get(), output, session, format);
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
                WAVEFORMATEX pcm{WAVE_FORMAT_PCM, 2, captureRate, captureRate * 4, 4, 16, 0};
                check(capture->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                    AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM, 0, 0, &pcm, nullptr), "Initialize process-only stereo loopback");
                capturePeriod = static_cast<REFERENCE_TIME>(output.defaultPeriodFrames) * 10000000 / 48000;
                captured.reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
                if (!captured.get()) throw std::runtime_error("Create loopback event failed");
                check(capture->SetEventHandle(captured.get()), "Set loopback event");
                check(capture->GetService(IID_PPV_ARGS(&samples)), "Open loopback buffers");
                recording.reserve(static_cast<size_t>(captureRate) * 4);
                check(capture->Start(), "Start loopback capture");
            }
            auto record = [&] {
                if (!loopback) return;
                UINT32 count = 0; check(samples->GetNextPacketSize(&count), "Read loopback packet size");
                while (count) {
                    BYTE *data = nullptr; DWORD flags = 0;
                    check(samples->GetBuffer(&data, &count, &flags, nullptr, nullptr), "Acquire loopback samples");
                    bool tooLong = recording.size() + static_cast<size_t>(count) * 2 > static_cast<size_t>(captureRate) * 4;
                    if (!tooLong) {
                        size_t offset = recording.size(); recording.resize(offset + static_cast<size_t>(count) * 2);
                        if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT)) {
                            const auto *pcm = reinterpret_cast<const int16_t *>(data);
                            for (size_t i = 0; i < static_cast<size_t>(count) * 2; ++i) recording[offset + i] = pcm[i] / 32768.0f;
                        }
                    }
                    if (capturePackets++ && (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY)) ++captureDiscontinuities;
                    check(samples->ReleaseBuffer(count), "Release loopback samples");
                    if (tooLong) throw std::runtime_error("Loopback fixture exceeds its bounded two-second capacity");
                    check(samples->GetNextPacketSize(&count), "Read next loopback packet size");
                }
            };
            auto wait = [&] {
                HANDLE events[] = {output.event(), captured.get()};
                DWORD signaled = WaitForMultipleObjects(loopback ? 2 : 1, events, FALSE, 2000);
                if (signaled == WAIT_OBJECT_0) output.pump(false);
                else if (loopback && signaled == WAIT_OBJECT_0 + 1) record();
                else throw std::runtime_error("Audio endpoint stopped signaling");
            };
            uint64_t blocks = 0;
            while (source.peek() != EOF) {
                MIOSWireAudioBlock block{}; read(&block, sizeof block);
                if (block.bytes > format.frames_per_block * 8 || !block.bytes || block.bytes % 8) throw std::runtime_error("Invalid audio payload length");
                while (!output.available()) {
                    wait();
                }
                read(output.buffer(), block.bytes); output.submit(block); ++blocks; record();
            }
            while (!output.drained()) wait();
            if (loopback) {
                uint64_t end = GetTickCount64() + static_cast<uint64_t>((capturePeriod * 2 + 9999) / 10000);
                do {
                    if (WaitForSingleObject(captured.get(), 1000) != WAIT_OBJECT_0) throw std::runtime_error("Loopback tail did not arrive");
                    record();
                } while (GetTickCount64() < end);
                check(capture->Stop(), "Stop loopback capture"); record();
            }
            output.stop();
            std::array<double, 4> tones{};
            if (loopback) {
                size_t frames = recording.size() / 2, window = captureRate / 20, best = 0;
                if (frames < window || captureDiscontinuities) throw std::runtime_error("Loopback capture is incomplete or discontinuous");
                double energy = 0, maximum = -1;
                for (size_t i = 0; i < frames; ++i) {
                    energy += recording[i * 2] * recording[i * 2] + recording[i * 2 + 1] * recording[i * 2 + 1];
                    if (i >= window) energy -= recording[(i - window) * 2] * recording[(i - window) * 2] + recording[(i - window) * 2 + 1] * recording[(i - window) * 2 + 1];
                    if (i + 1 >= window && energy > maximum) { maximum = energy; best = i + 1 - window; }
                }
                for (unsigned channel = 0; channel < 2; ++channel) for (unsigned tone = 0; tone < 2; ++tone) {
                    double sine = 0, cosine = 0, step = 2 * 3.14159265358979323846 * (tone ? 660 : 440) / captureRate;
                    for (size_t i = 0; i < window; ++i) {
                        double value = recording[(best + i) * 2 + channel];
                        sine += value * std::sin(step * static_cast<double>(i)); cosine += value * std::cos(step * static_cast<double>(i));
                    }
                    tones[channel * 2 + tone] = 2 * std::hypot(sine, cosine) / static_cast<double>(window);
                }
            }
            std::ofstream report(argv[2]);
            report << "{\"blocks\":" << blocks << ",\"submitted_frames\":" << output.submittedFrames
                << ",\"discontinuities\":" << output.discontinuities << ",\"empty_buffer_observations\":" << output.emptyBufferObservations
                << ",\"device_default_period_frames\":" << output.defaultPeriodFrames << ",\"buffer_capacity_frames\":" << output.bufferFrames
                << ",\"reported_stream_latency_100ns\":" << output.streamLatency;
            if (loopback) report << ",\"volume_mute_native_readback_verified\":true,\"loopback_sample_rate\":" << captureRate
                << ",\"loopback_frames\":" << recording.size() / 2 << ",\"loopback_discontinuities\":" << captureDiscontinuities
                << ",\"shared_period_query_hresult\":" << sharedPeriodStatus << ",\"shared_default_frames\":" << sharedDefault
                << ",\"shared_fundamental_frames\":" << sharedFundamental << ",\"shared_min_frames\":" << sharedMin
                << ",\"shared_max_frames\":" << sharedMax
                << ",\"loopback_tone_amplitudes_left440_left660_right440_right660\":[" << tones[0] << ',' << tones[1] << ',' << tones[2] << ',' << tones[3] << ']';
            report << "}";
            if (!report) throw std::runtime_error("Write audio report failed");
        }
        CoUninitialize(); return 0;
    } catch (const std::exception &error) {
        if (apartment) CoUninitialize();
        std::fprintf(stderr, "%s\n", error.what()); return 1;
    }
}
