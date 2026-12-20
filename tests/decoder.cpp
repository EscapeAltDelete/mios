#define MIOS_VIDEO_DIAGNOSTICS
#include "../windows/video.h"
#include <deque>
#include <bcrypt.h>
struct Viewer {
    HWND window = nullptr;
    HANDLE stop = nullptr;
    const wchar_t *input = nullptr, *report = nullptr;
    bool consumerACKs = false, verifyPixels = false;
    std::atomic<int> result{1};
};


static std::string decodedHash(Video &video, UINT width, UINT height) {
    UINT slice;
    auto *texture = video.decodedTexture(slice);
    D3D11_TEXTURE2D_DESC layout;
    texture->GetDesc(&layout);
    auto stagingLayout = layout;
    stagingLayout.ArraySize = 1; stagingLayout.BindFlags = stagingLayout.MiscFlags = 0;
    stagingLayout.Usage = D3D11_USAGE_STAGING; stagingLayout.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Texture2D> staging;
    texture->GetDevice(&device); device->GetImmediateContext(&context);
    check(device->CreateTexture2D(&stagingLayout, nullptr, &staging), "Create fidelity readback texture");
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, texture, slice, nullptr);
    D3D11_MAPPED_SUBRESOURCE mapped;
    check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read decoded fidelity pixels");
    BCRYPT_HASH_HANDLE hash = nullptr;
    BYTE digest[32];
    try {
        check(HRESULT_FROM_NT(BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0)), "Create pixel hash");
        for (UINT plane = 0; plane < 2; ++plane)
            for (UINT y = 0; y < (plane ? height / 2 : height); ++y)
                check(HRESULT_FROM_NT(BCryptHashData(hash, static_cast<BYTE *>(mapped.pData) +
                    static_cast<size_t>(mapped.RowPitch) * (y + (plane ? layout.Height : 0)), width, 0)), "Hash visible decoded pixels");
        check(HRESULT_FROM_NT(BCryptFinishHash(hash, digest, sizeof digest, 0)), "Complete pixel hash");
    } catch (...) {
        if (hash) BCryptDestroyHash(hash);
        context->Unmap(staging.Get(), 0);
        throw;
    }
    BCryptDestroyHash(hash); context->Unmap(staging.Get(), 0);
    std::string text;
    for (BYTE value : digest) { char hex[3]; std::snprintf(hex, sizeof hex, "%02x", value); text += hex; }
    return text;
}

static bool readAll(HANDLE input, void *data, DWORD size, bool allowEnd = false) {
    DWORD offset = 0;
    while (offset < size) {
        DWORD bytes = 0;
        if (!ReadFile(input, static_cast<BYTE *>(data) + offset, size - offset, &bytes, nullptr)) {
            if (GetLastError() == ERROR_BROKEN_PIPE && allowEnd && !offset) return false;
            throw std::runtime_error("Read encoded stream failed or ended inside a frame");
        }
        if (!bytes) {
            if (allowEnd && !offset) return false;
            throw std::runtime_error("Encoded stream ended inside a frame");
        }
        offset += bytes;
    }
    return true;
}

static bool readHeader(HANDLE input, MIOSWireFrame &frame) {
    if (!readAll(input, &frame, static_cast<DWORD>(sizeof frame), true)) return false;
    if (frame.magic == MIOS_BOUNDARY_MAGIC) {
        if (frame.bytes) throw std::runtime_error("Invalid stream boundary length");
        return true;
    }
    if (frame.magic != MIOS_FRAME_MAGIC) throw std::runtime_error("Unknown stream message type");
    return true;
}

static void validateFrame(const MIOSWireFrame &frame, uint64_t sequence) {
    if (!frame.bytes || frame.bytes > MIOS_MAX_ACCESS_UNIT ||
        !frame.width || !frame.height || frame.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || frame.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        !frame.visible_width || !frame.visible_height || frame.visible_width > frame.width || frame.visible_height > frame.height || !frame.nominal_fps || frame.sequence != sequence ||
        (frame.codec != 0x68766331 && frame.codec != 0x61766331)) throw std::runtime_error("Invalid framed access unit");
}

static void acknowledge(uint64_t sequence) {
    DWORD written = 0;
    if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), &sequence, sizeof sequence, &written, nullptr) || written != sizeof sequence)
        throw std::runtime_error("Write GPU consumer acknowledgement failed");
}

static DWORD WINAPI runViewer(void *argument) {
    Viewer &viewer = *static_cast<Viewer *>(argument);
    HANDLE input = INVALID_HANDLE_VALUE;
    HRESULT apartment = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    try {
        check(apartment, "Initialize decoder apartment");
        if (std::wcscmp(viewer.input, L"-") == 0) {
            if (!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_INPUT_HANDLE), GetCurrentProcess(), &input, 0, FALSE, DUPLICATE_SAME_ACCESS))
                throw std::runtime_error("Open live input pipe failed");
        } else input = CreateFileW(viewer.input, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (input == INVALID_HANDLE_VALUE) throw std::runtime_error("Open encoded stream failed");
        MIOSWireFrame header;
        for (;;) {
            if (!readHeader(input, header)) throw std::runtime_error("Encoded stream is empty");
            if (header.magic != MIOS_BOUNDARY_MAGIC) break;
            if (header.sequence) throw std::runtime_error("Initial stream boundary has the wrong sequence");
        }
        validateFrame(header, 0);
        std::vector<uint64_t> decode, present;
        std::vector<std::string> hashes;
        uint64_t received = 0, decoded = 0, presentations = 0, inputViews = 0, outputViews = 0, packetAllocations = 0, packetReuses = 0, gpuQueryObjects = 0;
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        {
            Video video(viewer.window, viewer.stop);
            std::deque<MIOSWireFrame> pending;
            for (;;) {
                if (header.magic == MIOS_BOUNDARY_MAGIC) {
                    if (header.sequence != received) throw std::runtime_error("Stream boundary does not follow the received frames");
                    video.drain();
                    while (video.present(pending.empty() ? nullptr : &pending.front())) {
                        video.waitForGPU();
                        if (viewer.verifyPixels) hashes.push_back(decodedHash(video, pending.front().width, pending.front().height));
                        if (viewer.consumerACKs) acknowledge(decoded);
                        ++decoded;
                        pending.pop_front();
                    }
                    if (decoded != received) throw std::runtime_error("Decoder did not consume the complete old stream");
                    if (!readHeader(input, header)) break;
                    continue;
                }
                validateFrame(header, received);
                video.configure(header);
                readAll(input, video.input(header.bytes), header.bytes);
                LARGE_INTEGER begin, submitted, rendered;
                QueryPerformanceCounter(&begin);
                pending.push_back(header);
                ++received;
                if (!video.submit(header)) throw std::runtime_error("Decoder blocked after draining the available output");
                QueryPerformanceCounter(&submitted);
                while (video.present(pending.empty() ? nullptr : &pending.front())) {
                    video.waitForGPU();
                    if (viewer.verifyPixels) hashes.push_back(decodedHash(video, pending.front().width, pending.front().height));
                    if (viewer.consumerACKs) acknowledge(decoded);
                    ++decoded;
                    pending.pop_front();
                }
                QueryPerformanceCounter(&rendered);
                decode.push_back(static_cast<uint64_t>((submitted.QuadPart - begin.QuadPart) * 1000000000 / frequency.QuadPart));
                present.push_back(static_cast<uint64_t>((rendered.QuadPart - submitted.QuadPart) * 1000000000 / frequency.QuadPart));
                if (!readHeader(input, header)) break;
            }
            video.drain();
            while (video.present(pending.empty() ? nullptr : &pending.front())) {
                video.waitForGPU();
                if (viewer.verifyPixels) hashes.push_back(decodedHash(video, pending.front().width, pending.front().height));
                if (viewer.consumerACKs) acknowledge(decoded);
                ++decoded;
                pending.pop_front();
            }
            presentations = video.presentationCalls;
            inputViews = video.inputViewCreations; outputViews = video.outputViewCreations;
            packetAllocations = video.packetAllocations; packetReuses = video.packetReuses; gpuQueryObjects = video.gpuQueryCreations;
        }
        FILE *report = nullptr;
        if (_wfopen_s(&report, viewer.report, L"wb") || !report) throw std::runtime_error("Create hardware decoder report failed");
        std::fprintf(report, "{\"received\":%llu,\"decoded_frames\":%llu,\"present_calls\":%llu,\"input_views_created\":%llu,\"output_views_created\":%llu,\"packet_allocations\":%llu,\"packet_reuses\":%llu,\"gpu_query_objects_created\":%llu,\"gpu_surfaces_required\":true,\"frames\":[", static_cast<unsigned long long>(received), static_cast<unsigned long long>(decoded), static_cast<unsigned long long>(presentations), static_cast<unsigned long long>(inputViews), static_cast<unsigned long long>(outputViews), static_cast<unsigned long long>(packetAllocations), static_cast<unsigned long long>(packetReuses), static_cast<unsigned long long>(gpuQueryObjects));
        for (size_t i = 0; i < decode.size(); ++i) std::fprintf(report, "%s{\"submit_ns\":%llu,\"receive_and_present_ns\":%llu}", i ? "," : "", static_cast<unsigned long long>(decode[i]), static_cast<unsigned long long>(present[i]));
        std::fprintf(report, "],\"visible_nv12_sha256\":[");
        for (size_t i = 0; i < hashes.size(); ++i) std::fprintf(report, "%s\"%s\"", i ? "," : "", hashes[i].c_str());
        std::fprintf(report, "]}\n");
        std::fclose(report);
        if (received != decoded) throw std::runtime_error("Native decoder did not return every access unit");
        viewer.result = 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
    }
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (SUCCEEDED(apartment)) CoUninitialize();
    PostMessageW(viewer.window, WM_CLOSE, 0, 0);
    return 0;
}

static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, w, l);
}

static void pyroRoundTrip() {
    constexpr unsigned w = 320, h = 192;
    ComPtr<IDXGIFactory4> factory;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> immediate;
    ComPtr<ID3D11DeviceContext4> consumer;
    check(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "Create WARP factory");
    check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "Find WARP adapter");
    DXGI_ADAPTER_DESC desc{};
    check(adapter->GetDesc(&desc), "Identify WARP adapter");
    check(D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &immediate), "Create WARP consumer");
    check(immediate.As(&consumer), "Get WARP fence context");
    EmberwaveContext *gpu = nullptr;
    checkPyro(emberwave_context_create_d3d12(desc.AdapterLuid.LowPart, desc.AdapterLuid.HighPart, &gpu));
    std::unique_ptr<EmberwaveContext, decltype(&emberwave_context_destroy)> context(gpu, emberwave_context_destroy);
    EmberwaveEncoder *encoder = nullptr;
    EmberwaveSignalling color{sizeof color, EMBERWAVE_MATRIX_BT709, EMBERWAVE_RANGE_LIMITED,
        EMBERWAVE_SITING_LEFT, EMBERWAVE_PRIMARIES_SRGB, EMBERWAVE_TRANSFER_SRGB};
    checkPyro(emberwave_encoder_create(gpu, w, h, EMBERWAVE_CHROMA_420, &color, &encoder));
    std::unique_ptr<EmberwaveEncoder, decltype(&emberwave_encoder_destroy)> source(encoder, emberwave_encoder_destroy);
    PyroWave wave;
    wave.open(gpu, device.Get(), w, h);
    D3D11_TEXTURE2D_DESC layout{};
    wave.texture->GetDesc(&layout);
    layout.Usage = D3D11_USAGE_STAGING; layout.BindFlags = layout.MiscFlags = 0;
    layout.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    check(device->CreateTexture2D(&layout, nullptr, &staging), "Create PyroWave readback");
    std::vector<uint8_t> rgb(w*h*4, 255), frame(w*h/8);
    for (unsigned phase : {0u, 120u}) {
        for (unsigned i = 0; i < w*h; ++i)
            for (unsigned c = 0; c < 3; ++c) rgb[i*4+c] = static_cast<uint8_t>(phase + (i % w)*100/w + 12);
        size_t bytes = 0;
        checkPyro(emberwave_encoder_encode_rgb(encoder, {rgb.data(), w*4, rgb.size()}, EMBERWAVE_TEXTURE_RGBA8,
            frame.data(), frame.size(), &bytes));
        if (!bytes || bytes > frame.size() || !wave.submit(frame.data(), bytes) || wave.submit(frame.data(), bytes))
            throw std::runtime_error("PyroWave frame budget or submission order");
        wave.decode(consumer.Get());
        immediate->CopyResource(staging.Get(), wave.texture.Get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        check(immediate->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Read PyroWave GPU output");
        unsigned error = 0;
        for (unsigned y = 0; y < h; ++y) {
            auto row = static_cast<uint8_t *>(mapped.pData) + y * mapped.RowPitch;
            for (unsigned x = 0; x < w; ++x)
                for (unsigned c = 0; c < 3; ++c) error += std::abs(int(row[4*x+2-c]) - rgb[(y*w+x)*4+c]);
        }
        immediate->Unmap(staging.Get(), 0);
        if (error > w*h*3*3) throw std::runtime_error("PyroWave gradient reconstruction failed");
    }
    std::puts("PyroWave: two independent DX12 WARP frames reconstructed within 3 levels mean absolute error");
}

int wmain(int argc, wchar_t **argv) {
    if (argc == 2 && std::wcscmp(argv[1], L"--self-test") == 0) {
        try {
            if (avcodec_version() != LIBAVCODEC_VERSION_INT || avutil_version() != LIBAVUTIL_VERSION_INT ||
                std::string(avcodec_license()) != "LGPL version 2.1 or later")
                throw std::runtime_error("Unexpected decoder dependency version or licence");
            for (auto codec : {AV_CODEC_ID_H264, AV_CODEC_ID_HEVC}) {
                const AVCodec *decoder = avcodec_find_decoder(codec);
                bool supported = false;
                if (decoder) for (int i = 0; const auto *config = avcodec_get_hw_config(decoder, i); ++i)
                    supported |= config->pix_fmt == AV_PIX_FMT_D3D11 && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX);
                if (!supported) throw std::runtime_error("Required hardware decoder missing");
            }
            std::puts("Pinned LGPL H.264/HEVC D3D11VA dependency passed");
            std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
            if (!packet) throw std::bad_alloc();
            if (prepareCompressedPacket(packet.get(), 1024)) throw std::runtime_error("An empty packet was reused");
            AVBuffer *original = packet->buf->buffer;
            std::memset(packet->data, 0x5a, 1024); packet->flags = AV_PKT_FLAG_KEY;
            packet->data += sizeof(MIOSWireFrame); packet->size -= sizeof(MIOSWireFrame);
            if (!prepareCompressedPacket(packet.get(), 64) || packet->buf->buffer != original ||
                packet->data != packet->buf->data || packet->size != 64 || packet->flags)
                throw std::runtime_error("Writable compressed storage was not reused or reset");
            for (unsigned i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; ++i)
                if (packet->data[64 + i]) throw std::runtime_error("Reused packet padding contains old payload bytes");
            std::unique_ptr<AVBufferRef, FreeBuffer> retained{av_buffer_ref(packet->buf)};
            if (!retained) throw std::bad_alloc();
            if (prepareCompressedPacket(packet.get(), 128) || packet->buf->buffer == retained->buffer)
                throw std::runtime_error("Decoder-owned compressed storage was overwritten");
            for (unsigned i = 0; i < 64; ++i)
                if (retained->data[i] != 0x5a) throw std::runtime_error("Retained decoder input was modified");
            if (prepareCompressedPacket(packet.get(), 8192) || packet->buf->size < 9000 + AV_INPUT_BUFFER_PADDING_SIZE)
                throw std::runtime_error("Compressed packet growth did not reserve space");
            original = packet->buf->buffer;
            std::memset(packet->data + 9000, 0x5a, AV_INPUT_BUFFER_PADDING_SIZE);
            if (!prepareCompressedPacket(packet.get(), 9000) || packet->buf->buffer != original || packet->size != 9000)
                throw std::runtime_error("Moderate packet growth reallocated reserved compressed storage");
            for (unsigned i = 0; i < AV_INPUT_BUFFER_PADDING_SIZE; ++i)
                if (packet->data[9000 + i]) throw std::runtime_error("Growing packet did not clear decoder padding");
            std::puts("Compressed storage reuse, padding, shared ownership and growth passed");
            MIOSWireFrame frame{};
            frame.color_primaries = frame.ycbcr_matrix = 1;
            for (uint8_t transfer : {uint8_t{1}, uint8_t{13}}) {
                frame.transfer_function = transfer;
                if (sourceColourSpace(frame) != DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709)
                    throw std::runtime_error("Supported SDR colour profile was mapped incorrectly");
            }
            for (unsigned field = 0; field < 4; ++field) {
                auto invalid = frame;
                if (field == 0) invalid.color_primaries = 0;
                if (field == 1) invalid.transfer_function = 16;
                if (field == 2) invalid.ycbcr_matrix = 9;
                if (field == 3) invalid.full_range = 1;
                bool rejected = false;
                try { sourceColourSpace(invalid); }
                catch (const std::runtime_error &) { rejected = true; }
                if (!rejected) throw std::runtime_error("Unsupported colour metadata was accepted");
            }
            std::puts("Colour contract: 2 supported profiles and 4 unsupported profiles passed");
            for (uint64_t codec : {uint64_t{MIOS_CODEC_H264}, uint64_t{MIOS_CODEC_HEVC}, uint64_t{MIOS_CODEC_PYROWAVE}})
                for (uint64_t height : {2048u, 1280u, 768u})
                    for (uint64_t fps : {30u, 60u})
                        for (uint64_t bitrate : {10000000u, 20000000u, 40000000u})
                            if (!MIOSModeIsValid({codec, height, fps, bitrate}))
                                throw std::runtime_error("A supported capture mode was rejected");
            const MIOSWireMode invalidModes[] = {
                {0, 2048, 60, 40000000}, {MIOS_CODEC_H264, UINT64_MAX, 60, 40000000},
                {MIOS_CODEC_H264, 1, 60, 40000000}, {MIOS_CODEC_H264, UINT16_MAX, 60, 40000000},
                {MIOS_CODEC_H264, 2048, 0, 40000000}, {MIOS_CODEC_HEVC, 2048, UINT32_MAX, 40000000},
                {MIOS_CODEC_HEVC, 2048, 60, 0}, {MIOS_CODEC_HEVC, 2048, 60, UINT64_MAX}
            };
            for (const auto &mode : invalidModes)
                if (MIOSModeIsValid(mode)) throw std::runtime_error("An invalid capture mode was accepted");
            std::puts("Mode contract: 54 supported modes and 8 invalid requests passed");
            pyroRoundTrip();
            for (auto mode : {MIOSWireMode{MIOS_CODEC_H264, 701, 120, 80000000}, MIOSWireMode{MIOS_CODEC_HEVC, 4320, 240, 300000000}})
                if (!MIOSModeIsValid(mode)) throw std::runtime_error("A device-independent mode was rejected");
            if (MIOSScaledWidth(1536, 2048, 1280) != 960 || MIOSScaledWidth(321, 701, 701) != 321 ||
                MIOSCodedDimension(321) != 322 || MIOSCodedDimension(701) != 702 || MIOSScaledWidth(8000, 4000, 2000) != 4000)
                throw std::runtime_error("Native aspect ratio or minimal chroma padding is incorrect");
            auto portrait = displayRect(321, 701, 1000, 1000, 0, false);
            uint16_t portraitU = 0, portraitV = 0;
            if (!displayPoint(portrait, 0, portrait.right - 1, portrait.bottom - 1, portraitU, portraitV, false) || portraitU != 65535 || portraitV != 65535)
                throw std::runtime_error("Tall-device touch mapping lost a visible edge");
            std::puts("Device-independent geometry, protocol range and edge mapping contracts passed (not hardware acceptance)");
              const uint16_t corners[4][4] = {{0,0,65535,65535},{0,65535,65535,0},{65535,65535,0,0},{65535,0,0,65535}};
              RECT rect{10, 20, 111, 221};
              for (unsigned rotation = 0; rotation < 4; ++rotation) {
                  uint16_t u = 0, v = 0;
                  if (!displayPoint(rect, rotation, 10, 20, u, v, false) || u != corners[rotation][0] || v != corners[rotation][1] ||
                      !displayPoint(rect, rotation, 110, 220, u, v, false) || u != corners[rotation][2] || v != corners[rotation][3] ||
                      displayPoint(rect, rotation, 9, 20, u, v, false) ||
                      !displayPoint(rect, rotation, 9, 20, u, v, true) || u != corners[rotation][0] || v != corners[rotation][1])
                      throw std::runtime_error("Rotated touch coordinate or edge contract failed");
                  POINT center{rect.left, 100};
                  LONG radius = pinchLimit(rect, center);
                  uint16_t u0 = 0, v0 = 0, u1 = 0, v1 = 0;
                  if (radius <= 0 || !displayPoint(rect, rotation, center.x - radius, center.y, u0, v0, false) ||
                      !displayPoint(rect, rotation, center.x + radius, center.y, u1, v1, false) ||
                      (rotation % 2 ? u0 != u1 || v0 == v1 : v0 != v1 || u0 == u1))
                      throw std::runtime_error("Pinch did not preserve two visible contacts across rotation");
              }
              auto fit = displayRect(1536, 2048, 1200, 900, 0, false);
              auto landscape = displayRect(1536, 2048, 1200, 900, 1, false);
              auto fill = displayRect(1536, 2048, 1200, 900, 0, true);
              if (fit.left != 262 || fit.right != 937 || fit.top || fit.bottom != 900 ||
                  landscape.left || landscape.top || landscape.right != 1200 || landscape.bottom != 900 ||
                  fill.left || fill.top || fill.right != 1200 || fill.bottom != 900)
                  throw std::runtime_error("Touch and GPU presentation aspect contracts differ");
              std::puts("Touch coordinate contract: four rotations, fitted edges, clamping and fill passed");
            return 0;
        } catch (const std::exception &error) {
            std::fprintf(stderr, "%s\n", error.what()); return 1;
        }
    }
    if ((argc != 3 && argc != 4) || (argc == 4 && std::wcscmp(argv[3], L"--consumer-acks") != 0 && std::wcscmp(argv[3], L"--verify-pixels") != 0)) {
        std::fprintf(stderr, "Usage: mios-decoder-test --self-test | encoded.mios|- report.json [--consumer-acks|--verify-pixels]\n"); return 2;
    }
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        std::fprintf(stderr, "Enable native per-monitor pixel coordinates failed\n"); return 1;
    }
    HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.lpfnWndProc = windowProc; cls.hInstance = instance; cls.lpszClassName = L"mios.hardware.viewer";
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    if (!RegisterClassW(&cls)) { std::fprintf(stderr, "Register diagnostic window failed\n"); return 1; }
    Viewer viewer;
    viewer.input = argv[1]; viewer.report = argv[2];
    viewer.consumerACKs = argc == 4 && std::wcscmp(argv[3], L"--consumer-acks") == 0;
    viewer.verifyPixels = argc == 4 && std::wcscmp(argv[3], L"--verify-pixels") == 0;
    viewer.stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    viewer.window = CreateWindowExW(0, cls.lpszClassName, L"mios hardware decoder validation", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT, 1280, 960, nullptr, nullptr, instance, nullptr);
    if (!viewer.stop || !viewer.window) { if (viewer.stop) CloseHandle(viewer.stop); std::fprintf(stderr, "Create diagnostic viewer failed\n"); return 1; }
    HANDLE worker = CreateThread(nullptr, 0, runViewer, &viewer, 0, nullptr);
    if (!worker) { DestroyWindow(viewer.window); CloseHandle(viewer.stop); return 1; }
    MSG message;
    while (GetMessageW(&message, nullptr, 0, 0) > 0) { TranslateMessage(&message); DispatchMessageW(&message); }
    SetEvent(viewer.stop);
    CancelSynchronousIo(worker);
    WaitForSingleObject(worker, INFINITE);
    CloseHandle(worker); CloseHandle(viewer.stop);
    return viewer.result;
}
