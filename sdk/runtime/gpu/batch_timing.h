#pragma once
#include <array>
#include <cstdint>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/log.h"
#include "gpu/state.h"

namespace gpu {

// Timestamp joined draw batches on a single direct queue. Both marks are in worker lists
// submitted together, so time spent waiting for the CPU to record a later batch is excluded.
class BatchTiming {
public:
    static constexpr UINT kNone = UINT_MAX;
    void Init(ID3D12Device* device, ID3D12CommandQueue* queue) {
        D3D12_QUERY_HEAP_DESC query{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 * kLimit, 0};
        D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = 2 * kLimit * sizeof(uint64_t);
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(queue->GetTimestampFrequency(&frequency_)) || !frequency_ ||
            FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(&queries_))) ||
            FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&read_)))) {
            queries_.Reset();
            LOGR("Batch GPU timing unavailable");
        }
    }
    void Begin(uint64_t frame) {
        active_ = queries_ && !failed_ && !fence_ && frame % 240 == 0;
        if (active_) { frame_ = frame; count_ = skipped_ = 0; }
    }
    bool Active() const { return active_; }
    bool Pending() const { return fence_ && !failed_; }
    template<class StateAt>
    UINT Reserve(size_t draws, StateAt state_at) {
        if (!active_ || !draws) return kNone;
        if (count_ == kLimit) { skipped_ += draws; return kNone; }
        Batch& b = batches_[count_];
        const State& first = state_at(0);
        b = {TargetOf(first), draws, false, StencilOf(first), false};
        for (size_t i = 1; i < draws && (!b.mixed || !b.stencil_mixed); ++i) {
            const State& next = state_at(i);
            b.mixed |= !(b.target == TargetOf(next));
            b.stencil_mixed |= b.stencil != StencilOf(next);
        }
        return 2 * count_++;
    }
    void Mark(ID3D12GraphicsCommandList* list, UINT index) const {
        if (index != kNone) list->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, index);
    }
    void End(ID3D12GraphicsCommandList* list, uint64_t submitted_fence) {
        if (!active_) return;
        active_ = false;
        if (!count_) return;
        list->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2 * count_, read_.Get(), 0);
        fence_ = submitted_fence;
    }
    void Retire(uint64_t completed) {
        if (!fence_ || completed < fence_ || failed_) return;
        D3D12_RANGE range{0, 2 * size_t(count_) * sizeof(uint64_t)};
        uint64_t* ticks = nullptr;
        if (completed == UINT64_MAX || FAILED(read_->Map(0, &range, reinterpret_cast<void**>(&ticks))) || !ticks) {
            failed_ = true;
            LOGR("Batch GPU timing disabled after device loss or readback failure");
            return;
        }
        for (UINT i = 0; i < count_; ++i) {
            const Batch& b = batches_[i];
            uint64_t first = ticks[2 * i], last = ticks[2 * i + 1];
            if (!first || last < first) { LOGR("Batch GPU timing invalid frame=%llu batch=%u", frame_, i); continue; }
            LOGR("Batch GPU frame=%llu batch=%u draws=%zu mixed=%u surface=%08X color=%08X depth=%08X mask=%08X ps=%u gpu_ms=%.4f stencil=%u stencil_mixed=%u",
                 frame_, i, b.draws, unsigned(b.mixed), b.target.surface, b.target.color, b.target.depth,
                 b.target.mask, unsigned(b.target.pixel), double(last - first) * 1000.0 / double(frequency_),
                 unsigned(b.stencil), unsigned(b.stencil_mixed));
        }
        D3D12_RANGE none{};
        read_->Unmap(0, &none);
        if (skipped_) LOGR("Batch GPU frame=%llu exceeded query capacity; omitted %zu parallel draws", frame_, skipped_);
        fence_ = 0;
    }
private:
    struct Target {
        uint32_t surface, color, depth, mask;
        bool pixel;
        bool operator==(const Target&) const = default;
    };
    static Target TargetOf(const State& s) {
        return {s.Reg(kRbSurfaceInfo), s.Reg(kRbColorInfo), s.Reg(kRbDepthInfo), s.Reg(kRbColorMask), s.ps != nullptr};
    }
    // Raw RB_DEPTHCONTROL bit 0, also used by FillDepthStencil. It does not name a semantic pass.
    static bool StencilOf(const State& s) { return (s.Reg(kRbDepthControl) & 1) != 0; }
    struct Batch { Target target; size_t draws; bool mixed, stencil, stencil_mixed; };
    static constexpr UINT kLimit = 128;
    std::array<Batch, kLimit> batches_{};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries_;
    Microsoft::WRL::ComPtr<ID3D12Resource> read_;
    uint64_t frame_ = 0, frequency_ = 0, fence_ = 0;
    UINT count_ = 0;
    size_t skipped_ = 0;
    bool active_ = false, failed_ = false;
};
} // namespace gpu
