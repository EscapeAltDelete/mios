#pragma once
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
#include <string>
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

inline unsigned sourceRotation(uint64_t transform) {
    if (transform == 0) return 0;
    if (transform == 4) return 1;
    if (transform == 3) return 2;
    if (transform == 7) return 3;
    throw std::runtime_error("Unverified source orientation: " + std::to_string(transform));
}

inline DXGI_COLOR_SPACE_TYPE sourceColourSpace(const MIOSWireFrame &frame) {
    if (frame.color_primaries != 1 || frame.ycbcr_matrix != 1 || frame.full_range ||
        (frame.transfer_function != 1 && frame.transfer_function != 13))
        throw std::runtime_error("Unsupported source colour metadata");
    return DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
}

struct DisplaySettings {
    std::atomic<unsigned> rotation{0};
    std::atomic<bool> stretch{false};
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
    ComPtr<ID3D11VideoProcessorOutputView> destination;
    ComPtr<ID3D11Texture2D> inputTexture;
    std::vector<ComPtr<ID3D11VideoProcessorInputView>> inputViews;
    DXGI_COLOR_SPACE_TYPE inputColour = DXGI_COLOR_SPACE_CUSTOM;
    Microsoft::WRL::Wrappers::Event completed;
    uint64_t fenceValue = 0, fenceDeadline = 0;
    UINT width = 0, height = 0, outputWidth = 0, outputHeight = 0;
    uint32_t codec = 0;
    bool draining = false, started = false;
    HWND window;
    HANDLE stop;
    DisplaySettings *display;
    ComPtr<IMFSample> displayed;
    uint64_t displayedTransform = 0;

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
        destination.Reset(); inputViews.clear(); inputTexture.Reset();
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
        ComPtr<ID3D11Texture2D> back;
        check(swap->GetBuffer(0, IID_PPV_ARGS(&back)), "Get output GPU buffer");
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputDescription{};
        outputDescription.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        check(video->CreateVideoProcessorOutputView(back.Get(), enumerator.Get(), &outputDescription, &destination), "Create GPU output view");
#ifdef MIOS_VIDEO_DIAGNOSTICS
        ++outputViewCreations;
#endif
        videoContext->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        videoContext->VideoProcessorSetStreamFrameFormat(processor.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        videoContext->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, inputColour);
        videoContext->VideoProcessorSetOutputColorSpace1(processor.Get(), DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
        D3D11_VIDEO_COLOR black{};
        black.RGBA.A = 1;
        videoContext->VideoProcessorSetOutputBackgroundColor(processor.Get(), FALSE, &black);
    }

public:
    uint64_t presentationCalls = 0;
#ifdef MIOS_VIDEO_DIAGNOSTICS
    uint64_t inputViewCreations = 0, outputViewCreations = 0;
#endif
    Video(HWND target, HANDLE cancellation, DisplaySettings *settings = nullptr):window(target),stop(cancellation),display(settings) {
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
    }
    void configure(const MIOSWireFrame &frame) {
        if (decoder && frame.codec == codec && frame.width == width && frame.height == height) {
            if (draining) {
                if (started) check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Resume decoder stream");
                draining = false;
            }
            return;
        }
        if (decoder && !draining) throw std::runtime_error("Coded stream changed without a consumption boundary");
        if (started) check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0), "Release old decoder stream");
        started = false;
        displayed.Reset();
        inputViews.clear(); inputTexture.Reset();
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
        draining = false;
    }
    void submit(IMFMediaBuffer *buffer, const MIOSWireFrame &frame) {
        if (!started) {
            check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0), "Start coded stream");
            started = true;
        }
        ComPtr<IMFSample> sample;
        check(MFCreateSample(&sample), "Create coded sample");
        check(sample->AddBuffer(buffer), "Attach encoded bytes");
        check(sample->SetSampleTime(frame.presentation_ns / 100), "Set source presentation timestamp");
        if (frame.keyframe) check(sample->SetUINT32(MFSampleExtension_CleanPoint, TRUE), "Mark keyframe");
        check(decoder->ProcessInput(0, sample.Get(), 0), "Submit compressed frame");
    }

    bool present(const MIOSWireFrame *expected) {
        if (!started) return false;
        MFT_OUTPUT_DATA_BUFFER output{};
        DWORD flags = 0;
        HRESULT status = decoder->ProcessOutput(0, 1, &output, &flags);
        if (output.pEvents) output.pEvents->Release();
        ComPtr<IMFSample> sample;
        sample.Attach(output.pSample);
        if (status == MF_E_TRANSFORM_NEED_MORE_INPUT) return false;
        if (status == MF_E_TRANSFORM_STREAM_CHANGE) { outputType(); return present(expected); }
        check(status, "Receive hardware decoded frame");
        if (!sample) throw std::runtime_error("Hardware decoder did not supply its output sample");
        if (!expected) throw std::runtime_error("Decoder returned an unexpected extra frame");
        LONGLONG timestamp;
        check(sample->GetSampleTime(&timestamp), "Read decoded frame timestamp");
        if (timestamp != expected->presentation_ns / 100) throw std::runtime_error("Decoded frame does not match its source metadata");
        auto colour = sourceColourSpace(*expected);
        if (inputColour != colour) {
            inputColour = colour;
            if (processor) videoContext->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, inputColour);
        }
        displayed = sample;
        displayedTransform = expected->transform_flags;
        render(sample.Get(), displayedTransform);
        return true;
    }
    void redraw() { if (displayed) { waitForGPU(); render(displayed.Get(), displayedTransform); waitForGPU(); } }
    HANDLE completionEvent() const { return completed.Get(); }
    uint64_t completionDeadline() const { return fenceDeadline; }
    bool gpuComplete() const {
        uint64_t value = fence->GetCompletedValue();
        if (value == UINT64_MAX) throw std::runtime_error("GPU completion fence reported device removal");
        return value >= fenceValue;
    }
    void waitForGPU() {
        bool cancelled = false;
        HANDLE waits[] = {completed.Get(), stop};
        while (!gpuComplete()) {
            uint64_t now = GetTickCount64();
            DWORD waited = WaitForMultipleObjects(cancelled ? 1 : 2, waits, FALSE,
                fenceDeadline > now ? static_cast<DWORD>(fenceDeadline - now) : 0);
            if (!cancelled && waited == WAIT_OBJECT_0 + 1) cancelled = true;
            else if (waited != WAIT_OBJECT_0) throw std::runtime_error("GPU completion failed or timed out");
        }
    }
    void render(IMFSample *sample, uint64_t transform) {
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
        if (!(layout.BindFlags & D3D11_BIND_DECODER) || layout.CPUAccessFlags || layout.Usage != D3D11_USAGE_DEFAULT)
            throw std::runtime_error("Decoder output is not a native GPU decode target: bind flags " + std::to_string(layout.BindFlags));
        if (layout.Format != DXGI_FORMAT_NV12 || layout.Width < width || layout.Height < height || layout.MipLevels != 1 || subresource >= layout.ArraySize)
            throw std::runtime_error("Unexpected native decoded texture layout");
        RECT client;
        if (!GetClientRect(window, &client)) throw std::runtime_error("Read output window dimensions failed");
        UINT w = static_cast<UINT>(client.right), h = static_cast<UINT>(client.bottom);
        if (!w || !h) return;
        if (!processor || w != outputWidth || h != outputHeight) resize(w, h);
        if (inputTexture.Get() != texture.Get()) {
            inputViews.clear(); inputViews.resize(layout.ArraySize); inputTexture = texture;
        }
        auto &input = inputViews[subresource];
        if (!input) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
            inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            inputDescription.Texture2D.ArraySlice = subresource;
            check(video->CreateVideoProcessorInputView(texture.Get(), enumerator.Get(), &inputDescription, &input), "Import decoded texture without readback");
#ifdef MIOS_VIDEO_DIAGNOSTICS
            ++inputViewCreations;
#endif
        }
        RECT source = {0, 0, static_cast<LONG>(width), static_cast<LONG>(height)};
        unsigned rotation = (sourceRotation(transform) + (display ? display->rotation.load() : 0)) % 4;
        UINT orientedWidth = rotation % 2 ? height : width, orientedHeight = rotation % 2 ? width : height;
        double scale = (std::min)(static_cast<double>(w) / orientedWidth, static_cast<double>(h) / orientedHeight);
        LONG dw = static_cast<LONG>(orientedWidth * scale), dh = static_cast<LONG>(orientedHeight * scale);
        if (display && display->stretch.load()) { dw = static_cast<LONG>(w); dh = static_cast<LONG>(h); }
        RECT target = {(static_cast<LONG>(w) - dw) / 2, (static_cast<LONG>(h) - dh) / 2, 0, 0};
        target.right = target.left + dw; target.bottom = target.top + dh;
        videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
        videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &target);
        videoContext->VideoProcessorSetStreamRotation(processor.Get(), 0, TRUE, static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(rotation));
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE; stream.pInputSurface = input.Get();
        check(videoContext->VideoProcessorBlt(processor.Get(), destination.Get(), 0, 1, &stream), "Present native decoded pixels through the GPU");
        fenceDeadline = GetTickCount64() + 5000;
        check(fenceContext->Signal(fence.Get(), ++fenceValue), "Signal decoded texture consumption");
        check(swap->Present(0, 0), "Present completed frame");
        ++presentationCalls;
        if (!gpuComplete()) check(fence->SetEventOnCompletion(fenceValue, completed.Get()), "Await decoded texture release fence");
    }
    void drain() {
        if (!decoder || draining) return;
        if (started) {
            check(decoder->ProcessMessage(MFT_MESSAGE_NOTIFY_END_OF_STREAM, 0), "End coded stream");
            check(decoder->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0), "Drain native decoder");
        }
        draining = true;
    }
};
