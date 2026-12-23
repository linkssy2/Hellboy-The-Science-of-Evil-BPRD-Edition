#pragma once
#include <d3d12.h>
#include <wrl/client.h>
#include <cstdint>
#include <span>
#include <vector>

namespace gpu {
inline uint64_t StackedCacheKey(std::span<const uint64_t> layers, uint32_t width, uint32_t height, uint32_t format) {
    uint64_t key = 14695981039346656037ull;
    auto add = [&](uint64_t value) { for (unsigned i = 0; i < 8; ++i) key = (key ^ uint8_t(value >> (i * 8))) * 1099511628211ull; };
    add(width); add(height); add(format); add(layers.size());
    for (uint64_t layer : layers) add(layer);
    return key;
}
struct StackedSlice {
    ID3D12Resource* resource = nullptr;
    D3D12_RESOURCE_STATES* state = nullptr;
    uint64_t revision = 0;
};
struct StackedStamp {
    std::vector<std::pair<ID3D12Resource*, uint64_t>> slices;
    bool Matches(std::span<const StackedSlice> source) const {
        if (slices.size() != source.size()) return false;
        for (size_t i = 0; i < source.size(); ++i)
            if (slices[i] != std::pair{source[i].resource, source[i].revision}) return false;
        return true;
    }
};

// Resolve layers are independent resources. Validate the entire set before recording any copy or changing ownership.
inline bool StackedDescription(std::span<const StackedSlice> source, D3D12_RESOURCE_DESC& result) {
    if (source.empty() || source.size() > 64) return false;
    for (size_t i = 0; i < source.size(); ++i) {
        if (!source[i].resource || !source[i].state) return false;
        auto d = source[i].resource->GetDesc();
        if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.DepthOrArraySize != 1 || d.MipLevels != 1 ||
            d.SampleDesc.Count != 1) return false;
        if (!i) result = d;
        else if (d.Width != result.Width || d.Height != result.Height || d.Format != result.Format) return false;
    }
    result.DepthOrArraySize = UINT16(source.size());
    result.Flags = D3D12_RESOURCE_FLAG_NONE;
    return true;
}

// Called on the render thread before draw workers. Retired resources remain owned by the frame fence.
template<class Transition, class Retire>
bool AssembleStackedTexture(ID3D12Device* device, ID3D12GraphicsCommandList* commands,
    std::span<const StackedSlice> source, Microsoft::WRL::ComPtr<ID3D12Resource>& destination,
    D3D12_RESOURCE_STATES& state, StackedStamp& stamp, Transition transition, Retire retire) {
    D3D12_RESOURCE_DESC d{};
    if (!StackedDescription(source, d)) return false;
    if (destination && stamp.Matches(source)) return true;
    bool replace = !destination;
    if (destination) {
        auto old = destination->GetDesc();
        replace = old.Width != d.Width || old.Height != d.Height || old.Format != d.Format ||
                  old.DepthOrArraySize != d.DepthOrArraySize;
    }
    if (replace) {
        Microsoft::WRL::ComPtr<ID3D12Resource> made;
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
        if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&made)))) return false;
        if (destination) retire(std::move(destination));
        destination = std::move(made);
        state = D3D12_RESOURCE_STATE_COPY_DEST;
    }
    transition(destination.Get(), state, D3D12_RESOURCE_STATE_COPY_DEST);
    for (UINT i = 0; i < source.size(); ++i) {
        transition(source[i].resource, *source[i].state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION from{source[i].resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION to{destination.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        to.SubresourceIndex = i;
        commands->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        // A later draw in the same batch may also sample a source as an ordinary 2D texture.
        transition(source[i].resource, *source[i].state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    }
    stamp.slices.clear();
    for (const auto& slice : source) stamp.slices.emplace_back(slice.resource, slice.revision);
    transition(destination.Get(), state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return true;
}
}  // namespace gpu
