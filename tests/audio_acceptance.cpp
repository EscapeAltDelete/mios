#include "../windows/audio.h"
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <string>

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
        if (argc != 3) throw std::runtime_error("Usage: mios-audio-test stream-file report-json");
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
            AudioOutput output(format, L""); output.setVolume(1, false);
            uint64_t blocks = 0;
            while (source.peek() != EOF) {
                MIOSWireAudioBlock block{}; read(&block, sizeof block);
                if (block.bytes > format.frames_per_block * 8 || !block.bytes || block.bytes % 8) throw std::runtime_error("Invalid audio payload length");
                while (!output.available()) {
                    if (WaitForSingleObject(output.event(), 2000) != WAIT_OBJECT_0) throw std::runtime_error("Audio output stopped signaling");
                    output.pump();
                }
                read(output.buffer(), block.bytes); output.submit(block); ++blocks;
            }
            while (!output.drained()) {
                if (WaitForSingleObject(output.event(), 2000) != WAIT_OBJECT_0) throw std::runtime_error("Audio output did not drain");
            }
            output.stop();
            std::ofstream report(argv[2]);
            report << "{\"blocks\":" << blocks << ",\"submitted_frames\":" << output.submittedFrames
                << ",\"discontinuities\":" << output.discontinuities << ",\"empty_buffer_observations\":" << output.emptyBufferObservations
                << ",\"device_default_period_frames\":" << output.defaultPeriodFrames << ",\"buffer_capacity_frames\":" << output.bufferFrames
                << ",\"reported_stream_latency_100ns\":" << output.streamLatency << "}";
            if (!report) throw std::runtime_error("Write audio report failed");
        }
        CoUninitialize(); return 0;
    } catch (const std::exception &error) {
        if (apartment) CoUninitialize();
        std::fprintf(stderr, "%s\n", error.what()); return 1;
    }
}
