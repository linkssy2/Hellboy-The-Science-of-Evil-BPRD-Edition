#pragma once
#include "gpu/backend_common.h"
#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <map>
#include <unordered_map>

namespace gpu::dx11 {
using Microsoft::WRL::ComPtr;

// A resolve's copy, read in place of the guest texture at its address.
struct Resolved {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;  // 2D, or a cube of its six faces
    std::vector<ComPtr<ID3D11RenderTargetView>> rtv;  // a face each
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0, height = 0;  // title texels
    float scale = 1;                 // host texels per title texel
    uint32_t faces = 1;
    int32_t copied = -1;  // the guest format a D3DX copy wrote, which block compressed fetches may read
    uint64_t revision = 0;  // unique across all writes and replacements on this device
};

class StackedViews {
    struct Array {
        ComPtr<ID3D11Texture2D> tex;
        ComPtr<ID3D11ShaderResourceView> srv;
        std::vector<uint64_t> revisions;
        uint64_t frame = 0;
        uint32_t width = 0, height = 0;
        DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    };
    // Exact layer addresses, including arrays sharing only their first layer.
    std::map<std::array<uint32_t, 3>, Array> arrays_;

public:
    struct Result {
        ID3D11ShaderResourceView* srv = nullptr;
        bool guest = false;
        uint32_t width = 0, height = 0;
    };

    // Never substitute a stale guest slice when only part of an array was resolved.
    Result Find(ID3D11Device* device, ID3D11DeviceContext* context, const xenos::TextureFetch& t,
                const std::unordered_map<uint64_t, Resolved>& resolved, uint64_t frame) {
        std::array<const Resolved*, 64> layers{};
        const auto n = t.stacked_layers;
        if (n < 2 || n > layers.size() || !t.base) return {};
        const auto levels = xenos::Levels(t);
        if (levels.empty() || !levels.front().face_stride) return {};
        const uint32_t stride = levels.front().face_stride;
        const auto& format = xenos::Info(t.format);
        uint32_t found = 0;
        for (uint32_t i = 0; i < n; ++i) {
            const uint64_t base = uint64_t(t.base) + uint64_t(i) * stride;
            if (base > UINT32_MAX) return {};
            auto it = resolved.find(ResolvedKey(uint32_t(base), 0));
            if (it == resolved.end()) continue;
            const auto& r = it->second;
            if (!r.tex || !r.revision || r.faces != 1 || r.width != t.width || r.height != t.height ||
                (format.block > 1 && r.copied != int32_t(t.format))) return {};
            if (i && layers[0] && (r.scale != layers[0]->scale || r.format != layers[0]->format)) return {};
            layers[i] = &r;
            ++found;
        }
        if (!found) return {nullptr, true};
        if (found != n) return {};

        auto& dst = arrays_[{t.base, stride, n}];
        dst.frame = frame;
        bool current = dst.srv != nullptr;
        for (uint32_t i = 0; i < n && current; ++i) current = dst.revisions[i] == layers[i]->revision;
        if (current) return {dst.srv.Get(), false, dst.width, dst.height};

        // Validate every slice before the first copy. CopySubresourceRegion has no error return.
        D3D11_TEXTURE2D_DESC desc{};
        for (uint32_t i = 0; i < n; ++i) {
            D3D11_TEXTURE2D_DESC d;
            layers[i]->tex->GetDesc(&d);
            if (d.ArraySize != 1 || d.MipLevels != 1 || d.SampleDesc.Count != 1 ||
                d.Format != layers[i]->format) return {};
            if (!i) desc = d;
            else if (d.Width != desc.Width || d.Height != desc.Height || d.Format != desc.Format) return {};
        }
        if (!dst.tex || desc.Width != dst.width || desc.Height != dst.height || desc.Format != dst.format) {
            desc.ArraySize = n;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            desc.MiscFlags = 0;
            desc.Usage = D3D11_USAGE_DEFAULT;
            desc.CPUAccessFlags = 0;
            ComPtr<ID3D11Texture2D> tex;
            ComPtr<ID3D11ShaderResourceView> srv;
            if (FAILED(device->CreateTexture2D(&desc, nullptr, &tex)) ||
                FAILED(device->CreateShaderResourceView(tex.Get(), nullptr, &srv))) return {};
            dst = {std::move(tex), std::move(srv), std::vector<uint64_t>(n), frame, desc.Width, desc.Height, desc.Format};
        }
        for (uint32_t i = 0; i < n; ++i) {
            if (dst.revisions[i] == layers[i]->revision) continue;
            context->CopySubresourceRegion(dst.tex.Get(), i, 0, 0, 0, layers[i]->tex.Get(), 0, nullptr);
            dst.revisions[i] = layers[i]->revision;
        }
        return {dst.srv.Get(), false, dst.width, dst.height};
    }

    // Changing scenes can move the same cascades to different addresses.
    void Retire(uint64_t frame) {
        std::erase_if(arrays_, [frame](const auto& entry) { return frame - entry.second.frame > 2; });
    }
};
}  // namespace gpu::dx11
