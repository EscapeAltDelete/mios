#include <windows.h>
#include <d3d10_1.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <codecapi.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cwchar>
#include <stdexcept>
#include <vector>
#include "../common/protocol.h"

using Microsoft::WRL::ComPtr;

static void check(HRESULT status, const char *operation) {
    if (FAILED(status)) {
        char text[256];
        std::snprintf(text, sizeof text, "%s: HRESULT 0x%08lx", operation, static_cast<unsigned long>(status));
        throw std::runtime_error(text);
    }
}

struct Viewer {
    HWND window = nullptr;
    HANDLE stop = nullptr;
    const wchar_t *input = nullptr, *report = nullptr;
    bool consumerACKs = false;
    std::atomic<int> result{1};
};

class Video {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext1> videoContext;
    ComPtr<ID3D11DeviceContext4> fenceContext;
    ComPtr<ID3D11Fence> fence;
    ComPtr<IMFDXGIDeviceManager> manager;
    ComPtr<IMFTransform> decoder;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    Microsoft::WRL::Wrappers::Event completed;
    uint64_t fenceValue = 0;
    UINT width = 0, height = 0, outputWidth = 0, outputHeight = 0;
    uint32_t codec = 0;
    bool draining = false;
    HWND window;
    HANDLE stop;

    void outputType() {
        for (DWORD index = 0;; ++index) {
            ComPtr<IMFMediaType> type;
            HRESULT status = decoder->GetOutputAvailableType(0, index, &type);
            if (status == MF_E_NO_MORE_TYPES) throw std::runtime_error("Decoder has no native NV12 output");
            check(status, "Get decoder output type");
            GUID format;
            check(type->GetGUID(MF_MT_SUBTYPE, &format), "Get output subtype");
            if (format == MFVideoFormat_NV12) {
                check(decoder->SetOutputType(0, type.Get(), 0), "Set GPU NV12 output");
                return;
            }
        }
    }

    void resize(UINT w, UINT h) {
        processor.Reset(); enumerator.Reset();
        if (w != outputWidth || h != outputHeight) {
            check(swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT), "Resize GPU output");
            outputWidth = w; outputHeight = h;
        }
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {60, 1};
        content.InputWidth = width; content.InputHeight = height;
        content.OutputFrameRate = {60, 1};
        content.OutputWidth = w; content.OutputHeight = h;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        check(video->CreateVideoProcessorEnumerator(&content, &enumerator), "Create native video processor enumerator");
        D3D11_VIDEO_PROCESSOR_CAPS capabilities;
        check(enumerator->GetVideoProcessorCaps(&capabilities), "Inspect hardware rotation capability");
        if (!(capabilities.FeatureCaps & D3D11_VIDEO_PROCESSOR_FEATURE_CAPS_ROTATION)) throw std::runtime_error("GPU video processor does not support native rotation");
        check(video->CreateVideoProcessor(enumerator.Get(), 0, &processor), "Create native video processor");
        videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        videoContext->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709);
        videoContext->VideoProcessorSetOutputColorSpace1(processor.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        D3D11_VIDEO_COLOR black{};
        black.RGBA.A = 1;
        videoContext->VideoProcessorSetOutputBackgroundColor(processor.Get(), FALSE, &black);
    }

public:
    uint64_t presentationCalls = 0;
    Video(HWND target, HANDLE cancellation, const MIOSWireFrame &frame):window(target),stop(cancellation) {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, 2, D3D11_SDK_VERSION, &device, nullptr, &context), "Create hardware D3D11 device");
        ComPtr<ID3D10Multithread> threads;
        check(device.As(&threads), "Get video context protection");
        threads->SetMultithreadProtected(TRUE);
        check(device.As(&video), "Get hardware video device");
        check(context.As(&videoContext), "Get video processor context");
        check(context.As(&fenceContext), "Get GPU fence context");
        ComPtr<ID3D11Device5> fenceDevice;
        check(device.As(&fenceDevice), "Get GPU fence device");
        check(fenceDevice->CreateFence(0, D3D11_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "Create GPU completion fence");
        completed.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!completed.IsValid()) throw std::runtime_error("Create GPU completion event failed");
        UINT token;
        check(MFCreateDXGIDeviceManager(&token, &manager), "Create decoder device manager");
        check(manager->ResetDevice(device.Get(), token), "Bind hardware decoder device");
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory2> factory;
        check(device.As(&dxgi), "Get DXGI device");
        check(dxgi->GetAdapter(&adapter), "Get GPU adapter");
        check(adapter->GetParent(IID_PPV_ARGS(&factory)), "Get swap chain factory");
        DXGI_SWAP_CHAIN_DESC1 description{};
        description.Width = 1; description.Height = 1;
        description.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        description.SampleDesc.Count = 1;
        description.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        description.BufferCount = 2;
        description.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
        description.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        check(factory->CreateSwapChainForHwnd(device.Get(), window, &description, nullptr, nullptr, &swap), "Create GPU display swap chain");
        check(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "Set native window association");
        ComPtr<IDXGISwapChain2> latency;
        check(swap.As(&latency), "Get swap chain latency control");
        check(latency->SetMaximumFrameLatency(1), "Bound GPU presentation queue");
        configure(frame);
    }
    void configure(const MIOSWireFrame &frame) {
        if (decoder && frame.codec == codec && frame.width == width && frame.height == height) {
            if (draining) {
                check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Resume decoder stream");
                draining = false;
            }
            return;
        }
        if (decoder && !draining) throw std::runtime_error("Coded stream changed without a consumption boundary");
        if (decoder) check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0), "Release old decoder stream");
        decoder.Reset();
        if (width != frame.width || height != frame.height) { processor.Reset(); enumerator.Reset(); }
        width = frame.width; height = frame.height; codec = frame.codec;
        MFT_REGISTER_TYPE_INFO input = {MFMediaType_Video, frame.codec == 0x68766331 ? MFVideoFormat_HEVC : MFVideoFormat_H264};
        IMFActivate **activations = nullptr;
        UINT count = 0;
        check(MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER,
            &input, nullptr, &activations, &count), "Discover native decoder");
        for (UINT i = 0; i < count; ++i) {
            ComPtr<IMFTransform> candidate;
            ComPtr<IMFAttributes> attributes;
            UINT32 aware = FALSE;
            HRESULT status = activations[i]->ActivateObject(IID_PPV_ARGS(&candidate));
            if (SUCCEEDED(status) && SUCCEEDED(candidate->GetAttributes(&attributes)) &&
                SUCCEEDED(attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware)) && aware && !decoder) decoder = candidate;
            activations[i]->Release();
        }
        CoTaskMemFree(activations);
        if (!decoder) throw std::runtime_error("No synchronous D3D11-aware decoder for this codec");
        ComPtr<IMFAttributes> attributes;
        check(decoder->GetAttributes(&attributes), "Get decoder attributes");
        check(attributes->SetUINT32(CODECAPI_AVLowLatencyMode, TRUE), "Set native low-latency decoding");
        check(decoder->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, reinterpret_cast<ULONG_PTR>(manager.Get())), "Attach hardware decoder manager");
        ComPtr<IMFMediaType> type;
        check(MFCreateMediaType(&type), "Create decoder input type");
        check(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video), "Set video input");
        check(type->SetGUID(MF_MT_SUBTYPE, input.guidSubtype), "Set coded format");
        check(MFSetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, width, height), "Set native dimensions");
        check(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive), "Set progressive input");
        check(MFSetAttributeRatio(type.Get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1), "Set square pixels");
        check(decoder->SetInputType(0, type.Get(), 0), "Configure hardware decoder input");
        outputType();
        check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0), "Start decoder");
        check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Start coded stream");
        draining = false;
    }
    void submit(IMFMediaBuffer *buffer, const MIOSWireFrame &frame) {
        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample), "Create coded sample");
        check(sample->AddBuffer(buffer), "Attach encoded bytes");
        check(sample->SetSampleTime(frame.presentation_ns / 100), "Set source presentation timestamp");
        if (frame.keyframe) check(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE), "Mark keyframe");
        check(decoder->ProcessInput(0, sample.Get(), 0), "Submit compressed frame");
    }

    bool present(uint64_t transform) {
        MFT_OUTPUT_DATA_BUFFER output{};
        DWORD flags = 0;
        HRESULT status = decoder->ProcessOutput(0, 1, &output, &flags);
        if (output.pEvents) output.pEvents->Release();
        ComPtr<IMFSample> sample;
        sample.Attach(output.pSample);
        if (status == MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
        if (status == MF_E_TRANSFORM_STREAM_CHANGE) { outputType(); return present(transform); }
        check(status, "Receive hardware decoded frame");
        if (!sample) throw std::runtime_error("Hardware decoder did not supply its output sample");
        ComPtr<IMFMediaBuffer> buffer;
        ComPtr<IMFDXGIBuffer> surface;
        ComPtr<ID3D11Texture2D> texture;
        UINT subresource = 0;
        check(sample->GetBufferByIndex(0, &buffer), "Get decoded buffer");
        check(buffer.As(&surface), "Require decoded GPU surface");
        check(surface->GetResource(IID_PPV_ARGS(&texture)), "Get decoded texture");
        check(surface->GetSubresourceIndex(&subresource), "Get decoded surface index");
        D3D11_TEXTURE2D_DESC layout;
        texture->GetDesc(&layout);
        if (layout.Format != DXGI_FORMAT_NV12 || layout.Width < width || layout.Height < height || layout.MipLevels != 1 || subresource >= layout.ArraySize)
            throw std::runtime_error("Unexpected native decoded texture layout");
        if (transform != 7) throw std::runtime_error("Source orientation has not yet been verified by this diagnostic viewer");
        RECT client;
        if (!GetClientRect(window, &client)) throw std::runtime_error("Read output window dimensions failed");
        UINT w = static_cast<UINT>(client.right), h = static_cast<UINT>(client.bottom);
        if (!w || !h) return true;
        if (!processor || w != outputWidth || h != outputHeight) resize(w, h);
        ComPtr<ID3D11VideoProcessorInputView> input;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
        inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        inputDescription.Texture2D.ArraySlice = subresource;
        check(video->CreateVideoProcessorInputView(texture.Get(), enumerator.Get(), &inputDescription, &input), "Import decoded texture without readback");
        ComPtr<ID3D11Texture2D> back;
        ComPtr<ID3D11VideoProcessorOutputView> destination;
        check(swap->GetBuffer(0, IID_PPV_ARGS(&back)), "Get output GPU buffer");
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDescription{};
        outputDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        check(video->CreateVideoProcessorOutputView(back.Get(), enumerator.Get(), &outputDescription, &destination), "Create GPU output view");
        RECT source = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        double scale = (std::min)(static_cast<double>(w) / height, static_cast<double>(h) / width);
        LONG dw = static_cast<LONG>(height * scale), dh = static_cast<LONG>(width * scale);
        RECT target = {(static_cast<LONG>(w) - dw) / 2, (static_cast<LONG>(h) - dh) / 2, 0, 0};
        target.right = target.left + dw; target.bottom = target.top + dh;
        videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
        videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &target);
        videoContext->VideoProcessorSetStreamRotation(processor.Get(), 0, TRUE, D3D11_VIDEO_PROCESSOR_ROTATION_270);
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE; stream.pInputSurface = input.Get();
        check(videoContext->VideoProcessorBlt(processor.Get(), destination.Get(), 0, 1, &stream), "Present native decoded pixels through the GPU");
        check(fenceContext->Signal(fence.Get(), ++fenceValue), "Signal decoded texture consumption");
        check(swap->Present(0, 0), "Present completed frame");
        ++presentationCalls;
        check(fence->SetEventOnCompletion(fenceValue, completed.Get()), "Await decoded texture release fence");
        HANDLE waits[] = {completed.Get(), stop};
        DWORD waited = WaitForMultipleObjects(2, waits, FALSE, 5000);
        if (waited == WAIT_OBJECT_0 + 1) {
            // Cancellation still has to preserve the decoded surface's GPU lifetime.
            if (WaitForSingleObject(completed.Get(), 5000) != WAIT_OBJECT_0) throw std::runtime_error("GPU completion timed out during cancellation");
            throw std::runtime_error("GPU presentation cancelled");
        }
        if (waited != WAIT_OBJECT_0) throw std::runtime_error("GPU completion failed or timed out");
        return true;
    }
    void drain() {
        if (draining) return;
        check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "End coded stream");
        check(decoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "Drain native decoder");
        draining = true;
    }
};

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
        !frame.width || !frame.height || frame.width > 2160 || frame.height > 2160 ||
        static_cast<uint64_t>(frame.width) * frame.height > 2160u * 1620u || frame.sequence != sequence ||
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
    bool started = false;
    try {
        check(apartment, "Initialize decoder apartment");
        check(MFStartup(MF_VERSION), "Initialize Media Foundation");
        started = true;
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
        uint64_t received = 0, decoded = 0, presentations = 0;
        LARGE_INTEGER frequency;
        QueryPerformanceFrequency(&frequency);
        {
            Video video(viewer.window, viewer.stop, header);
            uint64_t transform = header.transform_flags;
            for (;;) {
                if (header.magic == MIOS_BOUNDARY_MAGIC) {
                    if (header.sequence != received) throw std::runtime_error("Stream boundary does not follow the received frames");
                    video.drain();
                    while (video.present(transform)) {
                        if (viewer.consumerACKs) acknowledge(decoded);
                        ++decoded;
                    }
                    if (decoded != received) throw std::runtime_error("Decoder did not consume the complete old stream");
                    if (!readHeader(input, header)) break;
                    continue;
                }
                validateFrame(header, received);
                video.configure(header);
                ComPtr<IMFMediaBuffer> buffer;
                check(MFCreateMemoryBuffer(header.bytes, &buffer), "Allocate compressed input buffer");
                BYTE *bytes = nullptr;
                check(buffer->Lock(&bytes, nullptr, nullptr), "Map compressed input");
                try { readAll(input, bytes, header.bytes); }
                catch (...) { buffer->Unlock(); throw; }
                check(buffer->Unlock(), "Unmap compressed input");
                check(buffer->SetCurrentLength(header.bytes), "Set access unit length");
                LARGE_INTEGER begin, submitted, rendered;
                QueryPerformanceCounter(&begin);
                video.submit(buffer.Get(), header);
                QueryPerformanceCounter(&submitted);
                while (video.present(header.transform_flags)) {
                    if (viewer.consumerACKs) acknowledge(decoded);
                    ++decoded;
                }
                QueryPerformanceCounter(&rendered);
                decode.push_back(static_cast<uint64_t>((submitted.QuadPart - begin.QuadPart) * 1000000000 / frequency.QuadPart));
                present.push_back(static_cast<uint64_t>((rendered.QuadPart - submitted.QuadPart) * 1000000000 / frequency.QuadPart));
                ++received;
                transform = header.transform_flags;
                if (!readHeader(input, header)) break;
            }
            video.drain();
            while (video.present(transform)) {
                if (viewer.consumerACKs) acknowledge(decoded);
                ++decoded;
            }
            presentations = video.presentationCalls;
        }
        FILE *report = nullptr;
        if (_wfopen_s(&report, viewer.report, L"wb") || !report) throw std::runtime_error("Create hardware decoder report failed");
        std::fprintf(report, "{\"received\":%llu,\"decoded_frames\":%llu,\"present_calls\":%llu,\"gpu_surfaces_required\":true,\"frames\":[", static_cast<unsigned long long>(received), static_cast<unsigned long long>(decoded), static_cast<unsigned long long>(presentations));
        for (size_t i = 0; i < decode.size(); ++i) std::fprintf(report, "%s{\"submit_ns\":%llu,\"receive_and_present_ns\":%llu}", i ? "," : "", static_cast<unsigned long long>(decode[i]), static_cast<unsigned long long>(present[i]));
        std::fprintf(report, "]}\n");
        std::fclose(report);
        if (received != decoded) throw std::runtime_error("Native decoder did not return every access unit");
        viewer.result = 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
    }
    if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
    if (started) MFShutdown();
    if (SUCCEEDED(apartment)) CoUninitialize();
    PostMessageW(viewer.window, WM_CLOSE, 0, 0);
    return 0;
}

static LRESULT CALLBACK windowProc(HWND window, UINT message, WPARAM w, LPARAM l) {
    if (message == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(window, message, w, l);
}

int wmain(int argc, wchar_t **argv) {
    if ((argc != 3 && argc != 4) || (argc == 4 && std::wcscmp(argv[3], L"--consumer-acks") != 0)) {
        std::fprintf(stderr, "Usage: mios-viewer encoded.mios|- report.json [--consumer-acks]\n"); return 2;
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
    viewer.consumerACKs = argc == 4;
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
