#pragma once
#include <windows.h>
#include <d3d10_1.h>
#include <d3d11_4.h>
#include <dxgi1_6.h>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}
#include <memory>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <stdexcept>
#include <string>
#include <vector>
#include "../common/protocol.h"
#include "display_geometry.h"
#include "trace.h"

using Microsoft::WRL::ComPtr;

static void check(HRESULT status, const char *operation) {
    if (FAILED(status)) {
        char text[256];
        std::snprintf(text, sizeof text, "%s: HRESULT 0x%08lx", operation, static_cast<unsigned long>(status));
        throw std::runtime_error(text);
    }
}

static void checkAV(int status, const char *operation) {
    if (status < 0) {
        char text[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(status, text, sizeof text);
        throw std::runtime_error(std::string(operation) + ": " + text);
    }
}

struct FreeCodec { void operator()(AVCodecContext *p) const { avcodec_free_context(&p); } };
struct FreeFrame { void operator()(AVFrame *p) const { av_frame_free(&p); } };
struct FreePacket { void operator()(AVPacket *p) const { av_packet_free(&p); } };
struct FreeBuffer { void operator()(AVBufferRef *p) const { av_buffer_unref(&p); } };

inline bool prepareCompressedPacket(AVPacket *packet, uint32_t size) {
    size_t required = static_cast<size_t>(size) + AV_INPUT_BUFFER_PADDING_SIZE;
    bool reused = packet->buf && av_buffer_is_writable(packet->buf) && packet->buf->size >= required;
    if (reused) {
        packet->data = packet->buf->data;
        packet->size = static_cast<int>(size);
        std::memset(packet->data + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);
    } else {
        av_packet_unref(packet);
        checkAV(av_new_packet(packet, static_cast<int>(size)), "Allocate compressed packet");
    }
    packet->flags = 0;
    return reused;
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
    ComPtr<ID3D11Query> gpuDisjoint, gpuStart, gpuEnd;
    bool gpuTimingPending = false;
    std::unique_ptr<AVBufferRef, FreeBuffer> hardware;
    std::unique_ptr<AVCodecContext, FreeCodec> decoder;
    ComPtr<IDXGISwapChain1> swap;
    ComPtr<ID3D11VideoProcessorEnumerator> enumerator;
    ComPtr<ID3D11VideoProcessor> processor;
    ComPtr<ID3D11VideoProcessorOutputView> destination;
    ComPtr<ID3D11Texture2D> inputTexture;
    std::vector<ComPtr<ID3D11VideoProcessorInputView>> inputViews;
    DXGI_COLOR_SPACE_TYPE inputColour = DXGI_COLOR_SPACE_CUSTOM;
    Microsoft::WRL::Wrappers::Event completed, presentationReady;
    uint64_t fenceValue = 0, fenceDeadline = 0;
    UINT width = 0, height = 0, visibleWidth = 0, visibleHeight = 0, frameRate = 0, outputWidth = 0, outputHeight = 0;
    UINT configuredWidth = 0, configuredHeight = 0, configuredRotation = UINT_MAX;
    bool configuredStretch = false;
    uint32_t codec = 0;
    bool draining = false, started = false;
    HWND window;
    HANDLE stop;
    DisplaySettings *display;
    std::unique_ptr<AVFrame, FreeFrame> displayed{av_frame_alloc()}, output{av_frame_alloc()};
    std::unique_ptr<AVPacket, FreePacket> packet{av_packet_alloc()};
    uint64_t displayedTransform = 0;

    void resize(UINT w, UINT h) {
        destination.Reset(); inputViews.clear(); inputTexture.Reset();
        processor.Reset(); enumerator.Reset();
        configuredRotation = UINT_MAX;
        if (w != outputWidth || h != outputHeight) {
            check(swap->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT), "Resize GPU output");
            outputWidth = w; outputHeight = h;
        }
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputFrameRate = {frameRate, 1};
        content.InputWidth = width; content.InputHeight = height;
        content.OutputFrameRate = {frameRate, 1};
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
    bool measure = false;
    struct { uint64_t receiveBegin = 0, receiveEnd = 0, renderBegin = 0, bltEnd = 0, signalEnd = 0, presentBegin = 0, presentEnd = 0, waitBegin = 0, waitEnd = 0; UINT presentId = 0; bool rendered = false, beforeFence = false, afterFence = false; } timing;
#ifdef MIOS_VIDEO_DIAGNOSTICS
    uint64_t presentationCalls = 0;
    uint64_t inputViewCreations = 0, outputViewCreations = 0, packetAllocations = 0, packetReuses = 0, gpuQueryCreations = 0;
    ID3D11Texture2D *decodedTexture(UINT &slice) const {
        slice = static_cast<UINT>(reinterpret_cast<uintptr_t>(displayed->data[1]));
        return reinterpret_cast<ID3D11Texture2D *>(displayed->data[0]);
    }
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
        if (!displayed || !output || !packet) throw std::bad_alloc();
        av_log_set_level(AV_LOG_ERROR);
        hardware.reset(av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA));
        if (!hardware) throw std::bad_alloc();
        auto *hw = reinterpret_cast<AVHWDeviceContext *>(hardware->data);
        auto *d3d = static_cast<AVD3D11VADeviceContext *>(hw->hwctx);
        d3d->device = device.Get();
        d3d->device->AddRef();
        checkAV(av_hwdevice_ctx_init(hardware.get()), "Initialize hardware decode device");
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
        if (GetEnvironmentVariableW(L"MIOS_PRESENT_WAIT", nullptr, 0)) {
            HANDLE ready = latency->GetFrameLatencyWaitableObject();
            if (!ready) throw std::runtime_error("Get presentation readiness event");
            presentationReady.Attach(ready);
        }
    }
    void configure(const MIOSWireFrame &frame) {
        if (!frame.width || !frame.height || frame.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || frame.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            !frame.visible_width || !frame.visible_height || frame.visible_width > frame.width || frame.visible_height > frame.height ||
            !frame.nominal_fps || frame.nominal_fps > INT32_MAX) throw std::runtime_error("Invalid hardware video dimensions or frame rate");
        if (decoder && frame.codec == codec && frame.width == width && frame.height == height &&
            frame.visible_width == visibleWidth && frame.visible_height == visibleHeight && frame.nominal_fps == frameRate) {
            if (draining) { avcodec_flush_buffers(decoder.get()); draining = false; started = false; }
            return;
        }
        if (decoder && !draining) throw std::runtime_error("Coded stream changed without a consumption boundary");
        av_frame_unref(displayed.get()); av_frame_unref(output.get());
        inputViews.clear(); inputTexture.Reset(); decoder.reset();
        if (width != frame.width || height != frame.height || frameRate != frame.nominal_fps) { processor.Reset(); enumerator.Reset(); }
        width = frame.width; height = frame.height; visibleWidth = frame.visible_width; visibleHeight = frame.visible_height; frameRate = frame.nominal_fps; codec = frame.codec;
        D3D11_VIDEO_DECODER_DESC description{};
        description.Guid = codec == MIOS_CODEC_HEVC ? D3D11_DECODER_PROFILE_HEVC_VLD_MAIN : D3D11_DECODER_PROFILE_H264_VLD_NOFGT;
        description.SampleWidth = width; description.SampleHeight = height; description.OutputFormat = DXGI_FORMAT_NV12;
        UINT configurations = 0;
        check(video->GetVideoDecoderConfigCount(&description, &configurations), "Inspect native hardware decoder capability");
        if (!configurations) throw std::runtime_error("GPU does not support this codec and resolution");
        const AVCodec *implementation = avcodec_find_decoder(codec == MIOS_CODEC_HEVC ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
        if (!implementation) throw std::runtime_error("Required decoder is unavailable");
        bool supported = false;
        for (int i = 0; const auto *config = avcodec_get_hw_config(implementation, i); ++i)
            supported |= config->pix_fmt == AV_PIX_FMT_D3D11 && (config->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX);
        if (!supported) throw std::runtime_error("Required D3D11VA decoder is unavailable");
        decoder.reset(avcodec_alloc_context3(implementation));
        if (!decoder) throw std::bad_alloc();
        decoder->hw_device_ctx = av_buffer_ref(hardware.get());
        if (!decoder->hw_device_ctx) throw std::bad_alloc();
        decoder->get_format = [](AVCodecContext *, const AVPixelFormat *formats) {
            for (; *formats != AV_PIX_FMT_NONE; ++formats) if (*formats == AV_PIX_FMT_D3D11) return *formats;
            return AV_PIX_FMT_NONE;
        };
        decoder->width = static_cast<int>(width); decoder->height = static_cast<int>(height);
        decoder->max_pixels = int64_t{D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION} * D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
        decoder->framerate = {static_cast<int>(frameRate), 1};
        decoder->thread_count = 1; decoder->thread_type = 0;
        decoder->flags |= AV_CODEC_FLAG_LOW_DELAY;
        decoder->pkt_timebase = {1, 1000000000};
        checkAV(avcodec_open2(decoder.get(), implementation, nullptr), "Open hardware decoder");
        draining = started = false;
    }
    uint8_t *input(uint32_t size) {
        [[maybe_unused]] bool reused = prepareCompressedPacket(packet.get(), size);
#ifdef MIOS_VIDEO_DIAGNOSTICS
        packetReuses += reused; packetAllocations += !reused;
#endif
        return packet->data;
    }
    void useReassembledPacket(uint32_t bytes) {
        if (static_cast<size_t>(packet->size) != sizeof(MIOSWireFrame) + bytes)
            throw std::runtime_error("Wi-Fi packet does not match its frame header");
        packet->data += sizeof(MIOSWireFrame);
        packet->size = static_cast<int>(bytes);
    }
    bool submit(const MIOSWireFrame &frame) {
        packet->pts = packet->dts = frame.presentation_ns;
        if (frame.keyframe) packet->flags |= AV_PKT_FLAG_KEY;
        int status = avcodec_send_packet(decoder.get(), packet.get());
        if (status == AVERROR(EAGAIN)) return false;
        checkAV(status, "Submit compressed frame");
        started = true;
        return true;
    }
    bool present(const MIOSWireFrame *expected) {
        if (!started) return false;
        gpuTimingPending = false;
        if (measure) timing = {};
        if (measure) timing.receiveBegin = clockNS();
        int status = avcodec_receive_frame(decoder.get(), output.get());
        if (measure) timing.receiveEnd = clockNS();
        if (status == AVERROR(EAGAIN) || (status == AVERROR_EOF && draining)) return false;
        checkAV(status, "Receive hardware decoded frame");
        if (!expected) throw std::runtime_error("Decoder returned an unexpected extra frame");
        if (output->format != AV_PIX_FMT_D3D11 || output->width != static_cast<int>(width) ||
            output->height != static_cast<int>(height) || output->pts != expected->presentation_ns)
            throw std::runtime_error("Decoded frame does not match its source metadata");
        if (output->color_primaries != expected->color_primaries || output->color_trc != expected->transfer_function ||
            output->colorspace != expected->ycbcr_matrix || output->color_range != AVCOL_RANGE_MPEG)
            throw std::runtime_error("Decoded colour metadata does not match its source");
        auto colour = sourceColourSpace(*expected);
        if (inputColour != colour) {
            inputColour = colour;
            if (processor) videoContext->VideoProcessorSetStreamColorSpace1(processor.Get(), 0, inputColour);
        }
        av_frame_unref(displayed.get()); displayed.swap(output);
        displayedTransform = expected->transform_flags;
        render(displayed.get(), displayedTransform, true);
        return true;
    }
    void redraw() { if (displayed->buf[0]) { waitForGPU(); render(displayed.get(), displayedTransform); waitForGPU(); } }
    HANDLE completionEvent() const { return completed.Get(); }
    HRESULT presentationStatistics(DXGI_FRAME_STATISTICS &statistics) const { return swap->GetFrameStatistics(&statistics); }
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
    enum class GpuTimingState { skipped, pending, disjoint, ready };
    GpuTimingState gpuTiming(uint64_t &begin, uint64_t &end, uint64_t &frequency) {
        if (!gpuTimingPending) return GpuTimingState::skipped;
        gpuTimingPending = false;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
        HRESULT disjointStatus = context->GetData(gpuDisjoint.Get(), &data, sizeof data, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT beginStatus = context->GetData(gpuStart.Get(), &begin, sizeof begin, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        HRESULT endStatus = context->GetData(gpuEnd.Get(), &end, sizeof end, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        check(disjointStatus, "Read GPU timestamp reliability"); check(beginStatus, "Read GPU start timestamp"); check(endStatus, "Read GPU end timestamp");
        if (disjointStatus == S_FALSE || beginStatus == S_FALSE || endStatus == S_FALSE) return GpuTimingState::pending;
        if (data.Disjoint || !data.Frequency || end < begin) return GpuTimingState::disjoint;
        frequency = data.Frequency;
        return GpuTimingState::ready;
    }
    void render(AVFrame *frame, uint64_t transform, bool frameTiming = false) {
        if (measure && frameTiming) timing.renderBegin = clockNS();
        auto *texture = reinterpret_cast<ID3D11Texture2D *>(frame->data[0]);
        UINT subresource = static_cast<UINT>(reinterpret_cast<uintptr_t>(frame->data[1]));
        RECT client;
        if (!GetClientRect(window, &client)) throw std::runtime_error("Read output window dimensions failed");
        UINT w = static_cast<UINT>(client.right), h = static_cast<UINT>(client.bottom);
        if (!w || !h) return;
        if (!processor || w != outputWidth || h != outputHeight) resize(w, h);
        if (inputTexture.Get() != texture) {
            D3D11_TEXTURE2D_DESC layout;
            texture->GetDesc(&layout);
            if (!(layout.BindFlags & D3D11_BIND_DECODER) || layout.CPUAccessFlags || layout.Usage != D3D11_USAGE_DEFAULT)
                throw std::runtime_error("Decoder output is not a native GPU decode target: bind flags " + std::to_string(layout.BindFlags));
            if (layout.Format != DXGI_FORMAT_NV12 || layout.Width < width || layout.Height < height || layout.MipLevels != 1)
                throw std::runtime_error("Unexpected native decoded texture layout");
            inputViews.clear(); inputViews.resize(layout.ArraySize); inputTexture = texture;
        }
        if (subresource >= inputViews.size()) throw std::runtime_error("Unexpected native decoded texture slice");
        auto &input = inputViews[subresource];
        if (!input) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputDescription{};
            inputDescription.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            inputDescription.Texture2D.ArraySlice = subresource;
            check(video->CreateVideoProcessorInputView(texture, enumerator.Get(), &inputDescription, &input), "Import decoded texture without readback");
#ifdef MIOS_VIDEO_DIAGNOSTICS
            ++inputViewCreations;
#endif
        }
        unsigned rotation = (sourceRotation(transform) + (display ? display->rotation.load() : 0)) % 4;
        bool stretch = display && display->stretch.load();
        bool newSource = configuredRotation == UINT_MAX || configuredWidth != visibleWidth || configuredHeight != visibleHeight;
        if (newSource) {
            RECT source{0, 0, static_cast<LONG>(visibleWidth), static_cast<LONG>(visibleHeight)};
            videoContext->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &source);
            configuredWidth = visibleWidth; configuredHeight = visibleHeight;
        }
        if (newSource || configuredRotation != rotation || configuredStretch != stretch) {
            RECT target = displayRect(visibleWidth, visibleHeight, w, h, rotation, stretch);
            videoContext->VideoProcessorSetStreamDestRect(processor.Get(), 0, TRUE, &target);
            configuredStretch = stretch;
        }
        if (configuredRotation != rotation) {
            videoContext->VideoProcessorSetStreamRotation(processor.Get(), 0, TRUE, static_cast<D3D11_VIDEO_PROCESSOR_ROTATION>(rotation));
            configuredRotation = rotation;
        }
        if (presentationReady.IsValid()) {
            if (measure && frameTiming) timing.waitBegin = clockNS();
            HANDLE waits[] = {stop, presentationReady.Get()};
            if (WaitForMultipleObjects(2, waits, FALSE, 5000) != WAIT_OBJECT_0 + 1)
                throw std::runtime_error("Wait for presentation readiness ended");
            if (measure && frameTiming) timing.waitEnd = clockNS();
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE; stream.pInputSurface = input.Get();
        if (measure && frameTiming) {
            if (!gpuDisjoint) {
                D3D11_QUERY_DESC query{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
                check(device->CreateQuery(&query, &gpuDisjoint), "Create GPU timing reliability query");
                query.Query = D3D11_QUERY_TIMESTAMP;
                check(device->CreateQuery(&query, &gpuStart), "Create GPU start timestamp query");
                check(device->CreateQuery(&query, &gpuEnd), "Create GPU end timestamp query");
#ifdef MIOS_VIDEO_DIAGNOSTICS
                gpuQueryCreations += 3;
#endif
            }
            context->Begin(gpuDisjoint.Get()); context->End(gpuStart.Get());
        }
        check(videoContext->VideoProcessorBlt(processor.Get(), destination.Get(), 0, 1, &stream), "Present native decoded pixels through the GPU");
        if (measure && frameTiming) {
            context->End(gpuEnd.Get()); context->End(gpuDisjoint.Get()); gpuTimingPending = true; timing.rendered = true;
        }
        if (measure && frameTiming) timing.bltEnd = clockNS();
        fenceDeadline = GetTickCount64() + 5000;
        check(fenceContext->Signal(fence.Get(), ++fenceValue), "Signal decoded texture consumption");
        if (measure && frameTiming) {
            timing.signalEnd = clockNS();
            timing.beforeFence = gpuComplete();
            timing.presentBegin = clockNS();
        }
        check(swap->Present(0, 0), "Present completed frame");
        if (measure && frameTiming) {
            timing.presentEnd = clockNS();
            timing.afterFence = gpuComplete();
            check(swap->GetLastPresentCount(&timing.presentId), "Read present ID");
        }
#ifdef MIOS_VIDEO_DIAGNOSTICS
        ++presentationCalls;
#endif
        if (!gpuComplete()) check(fence->SetEventOnCompletion(fenceValue, completed.Get()), "Await decoded texture release fence");
    }
    void drain() {
        if (!decoder || draining) return;
        if (started) checkAV(avcodec_send_packet(decoder.get(), nullptr), "Drain hardware decoder");
        draining = true;
    }
};
