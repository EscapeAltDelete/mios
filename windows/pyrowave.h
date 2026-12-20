#pragma once
#include <emberwave.h>

inline void checkPyro(EmberwaveStatus status) {
    if (status != EMBERWAVE_STATUS_OK)
        throw std::runtime_error(std::string("PyroWave: ") + emberwave_last_error());
}

struct PyroWave {
    EmberwaveDecoder *decoder = nullptr;
    EmberwaveTexture *target = nullptr;
    EmberwaveD3D12Fence *signal = nullptr;
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11Fence> ready;
    uint64_t value = 0;
    bool pending = false;

    ~PyroWave() {
        if (target) emberwave_texture_destroy(target);
        if (signal) emberwave_d3d12_fence_destroy(signal);
        if (decoder) emberwave_decoder_destroy(decoder);
    }

    void open(EmberwaveContext *gpu, ID3D11Device *device, UINT width, UINT height) {
        checkPyro(emberwave_decoder_create(gpu, width, height, EMBERWAVE_CHROMA_420, &decoder));
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width; desc.Height = height; desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
        check(device->CreateTexture2D(&desc, nullptr, &texture), "Create PyroWave GPU output");
        ComPtr<IDXGIResource1> resource;
        check(texture.As(&resource), "Get shared video resource");
        HANDLE shared = nullptr;
        check(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &shared), "Share PyroWave output");
        auto status = emberwave_texture_from_d3d12(decoder, shared, &target);
        CloseHandle(shared);
        checkPyro(status);
        ComPtr<ID3D11Device5> device5;
        check(device->QueryInterface(IID_PPV_ARGS(&device5)), "Get shared fence device");
        check(device5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&ready)), "Create PyroWave fence");
        check(ready->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &shared), "Share PyroWave fence");
        status = emberwave_d3d12_fence_open(gpu, shared, &signal);
        CloseHandle(shared);
        checkPyro(status);
    }

    bool submit(const uint8_t *bytes, size_t size) {
        if (pending) return false;
        emberwave_decoder_clear(decoder);
        checkPyro(emberwave_decoder_push_packet(decoder, bytes, size));
        if (!emberwave_decoder_is_ready(decoder, 0)) throw std::runtime_error("Incomplete PyroWave frame");
        pending = true;
        return true;
    }

    void decode(ID3D11DeviceContext4 *consumer) {
        // The previous blit has retired before present() reuses this target.
        EmberwaveD3D12Sync sync{sizeof sync, nullptr, 0, signal, ++value};
        checkPyro(emberwave_decoder_submit_texture_d3d12(decoder, nullptr, target, &sync));
        check(consumer->Wait(ready.Get(), value), "Order PyroWave decode before presentation");
        pending = false;
    }
};
