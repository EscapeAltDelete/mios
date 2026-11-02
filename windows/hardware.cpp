#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>
#include <cstdio>
#include <vector>

using Microsoft::WRL::ComPtr;

static void jsonString(const wchar_t *value) {
    int size = WideCharToMultiByte(CP_UTF8, 0, value, -1, nullptr, 0, nullptr, nullptr);
    std::vector<char> utf8(static_cast<size_t>(size));
    if (size) WideCharToMultiByte(CP_UTF8, 0, value, -1, utf8.data(), size, nullptr, nullptr);
    std::putchar('"');
    for (int i = 0; i + 1 < size; ++i) {
        unsigned char c = static_cast<unsigned char>(utf8[static_cast<size_t>(i)]);
        if (c == '"' || c == '\\') std::putchar('\\');
        if (c < 32) std::printf("\\u%04x", c);
        else std::putchar(c);
    }
    std::putchar('"');
}

int main() {
    HRESULT status = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(status)) { std::fprintf(stderr, "COM initialization: 0x%08lx\n", static_cast<unsigned long>(status)); return 1; }
    status = MFStartup(MF_VERSION);
    if (FAILED(status)) { std::fprintf(stderr, "Media Foundation initialization: 0x%08lx\n", static_cast<unsigned long>(status)); CoUninitialize(); return 1; }
    int result = 0;
    {
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11DeviceContext> context;
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        status = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
            levels, 2, D3D11_SDK_VERSION, &device, nullptr, &context);
        ComPtr<ID3D11VideoDevice> video;
        if (SUCCEEDED(status)) status = device.As(&video);
        if (FAILED(status)) {
            std::fprintf(stderr, "Required hardware video device: 0x%08lx\n", static_cast<unsigned long>(status));
            result = 1;
        } else {
            const GUID profiles[] = {D3D11_DECODER_PROFILE_H264_VLD_NOFGT, D3D11_DECODER_PROFILE_HEVC_VLD_MAIN};
            const GUID formats[] = {MFVideoFormat_H264, MFVideoFormat_HEVC};
            const char *names[] = {"h264", "hevc"};
            std::printf("{\"hardware_device\":true,\"codecs\":[");
            for (unsigned i = 0; i < 2; ++i) {
                BOOL supported = FALSE;
                HRESULT formatStatus = video->CheckVideoDecoderFormat(&profiles[i], DXGI_FORMAT_NV12, &supported);
                D3D11_VIDEO_DECODER_DESC description = {profiles[i], 1620, 2160, DXGI_FORMAT_NV12};
                UINT configurations = 0;
                HRESULT configStatus = video->GetVideoDecoderConfigCount(&description, &configurations);
                ComPtr<ID3D11VideoDecoder> decoder;
                HRESULT decoderStatus = E_FAIL;
                for (UINT c = 0; SUCCEEDED(configStatus) && c < configurations && !decoder; ++c) {
                    D3D11_VIDEO_DECODER_CONFIG configuration;
                    decoderStatus = video->GetVideoDecoderConfig(&description, c, &configuration);
                    if (SUCCEEDED(decoderStatus)) decoderStatus = video->CreateVideoDecoder(&description, &configuration, &decoder);
                }
                std::printf("%s{\"codec\":\"%s\",\"nv12_supported\":%s,\"format_status\":%ld,\"configurations\":%u,\"config_status\":%ld,\"native_decoder_created\":%s,\"decoder_status\":%ld,\"transforms\":[",
                    i ? "," : "", names[i], supported ? "true" : "false", static_cast<long>(formatStatus), configurations,
                    static_cast<long>(configStatus), decoder ? "true" : "false", static_cast<long>(decoderStatus));
                MFT_REGISTER_TYPE_INFO input = {MFMediaType_Video, formats[i]};
                IMFActivate **activations = nullptr;
                UINT count = 0;
                HRESULT enumeration = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_ALL, &input, nullptr, &activations, &count);
                for (UINT t = 0; SUCCEEDED(enumeration) && t < count; ++t) {
                    wchar_t *name = nullptr;
                    activations[t]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &name, nullptr);
                    ComPtr<IMFTransform> transform;
                    HRESULT activation = activations[t]->ActivateObject(IID_PPV_ARGS(&transform));
                    ComPtr<IMFAttributes> attributes;
                    UINT32 aware = FALSE;
                    if (SUCCEEDED(activation) && SUCCEEDED(transform->GetAttributes(&attributes))) attributes->GetUINT32(MF_SA_D3D11_AWARE, &aware);
                    std::printf("%s{\"name\":", t ? "," : "");
                    jsonString(name ? name : L"");
                    std::printf(",\"activation_status\":%ld,\"d3d11_aware\":%s}", static_cast<long>(activation), aware ? "true" : "false");
                    CoTaskMemFree(name);
                    transform.Reset();
                    activations[t]->ShutdownObject();
                    activations[t]->Release();
                }
                CoTaskMemFree(activations);
                std::printf("],\"enumeration_status\":%ld}", static_cast<long>(enumeration));
            }
            std::printf("]}\n");
        }
    }
    MFShutdown();
    CoUninitialize();
    return result;
}
