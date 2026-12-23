#pragma once
#include <array>
#include <cstdint>
#include <utility>
#include <d3d12.h>
#include <wrl/client.h>

#include "core/log.h"

namespace gpu {

// Render-thread-only diagnostic. Each interval stays within one submitted list;
// existing Submit(true) boundaries split a scope rather than timing the CPU wait.
class SerialTiming {
public:
    enum class Kind : unsigned { Draw, Prepare, Resolve, Copy, Clear, Display, TileRestore, Count };
    static constexpr unsigned kKinds = unsigned(Kind::Count);
    class Scope {
    public:
        Scope() = default;
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
        Scope(Scope&& from) noexcept : owner_(std::exchange(from.owner_, nullptr)) {}
        ~Scope() { Finish(); }
        void Finish() { if (auto* owner = std::exchange(owner_, nullptr)) owner->Leave(); }
    private:
        friend class SerialTiming;
        explicit Scope(SerialTiming* owner) : owner_(owner) {}
        SerialTiming* owner_ = nullptr;
    };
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
            queries_.Reset(); read_.Reset();
            LOGR("Serial GPU timing unavailable");
        }
    }
    void Begin(uint64_t frame, bool eligible) {
        active_ = queries_ && !failed_ && !fence_ && eligible && frame % 240 == 0;
        if (!active_) return;
        frame_ = frame; count_ = omitted_ = depth_ = 0;
        discarded_ = false; items_.fill(0); list_ = nullptr;
    }
    // A null list is the worker/default-off call path; it does not inspect mutable state.
    Scope Measure(ID3D12GraphicsCommandList* list, Kind kind, uint64_t items = 1) {
        if (!list || !active_ || discarded_) return {};
        if (!depth_++) {
            kind_ = kind;
            items_[unsigned(kind)] += items;
            Resume(list);
        }
        return Scope(this);
    }
    void Split() {
        if (!list_) return;
        list_->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * (count_ - 1) + 1);
        list_ = nullptr;
    }
    void Resume(ID3D12GraphicsCommandList* list) {
        if (!active_ || !depth_ || discarded_ || list_) return;
        if (count_ == kLimit) { ++omitted_; return; }
        kinds_[count_] = kind_;
        list->EndQuery(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 2 * count_++);
        list_ = list;
    }
    void Discard() { if (active_) discarded_ = true; }
    void End(ID3D12GraphicsCommandList* list, uint64_t submitted_fence) {
        if (!active_) return;
        if (depth_) { discarded_ = true; Split(); depth_ = 0; }
        active_ = false;
        if (!count_) return;
        list->ResolveQueryData(queries_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2 * count_, read_.Get(), 0);
        fence_ = submitted_fence;
    }
    bool Pending() const { return fence_ && !failed_; }
    void Retire(uint64_t completed) {
        if (!fence_ || completed < fence_ || failed_) return;
        D3D12_RANGE range{0, 2 * size_t(count_) * sizeof(uint64_t)};
        uint64_t* ticks = nullptr;
        if (completed == UINT64_MAX || FAILED(read_->Map(0, &range, reinterpret_cast<void**>(&ticks))) || !ticks) {
            failed_ = true;
            LOGR("Serial GPU timing disabled after device loss or readback failure");
            return;
        }
        std::array<uint64_t, kKinds> elapsed{};
        std::array<unsigned, kKinds> segments{};
        unsigned invalid = 0;
        for (UINT i = 0; i < count_; ++i) {
            uint64_t first = ticks[2 * i], last = ticks[2 * i + 1];
            if (!first || last < first) { ++invalid; continue; }
            const unsigned kind = unsigned(kinds_[i]);
            if (last - first > UINT64_MAX - elapsed[kind]) { ++invalid; continue; }
            elapsed[kind] += last - first; ++segments[kind];
        }
        D3D12_RANGE none{}; read_->Unmap(0, &none);
        static constexpr const char* names[] = {"draw", "prepare", "resolve", "copy", "clear", "display", "tile_restore"};
        static_assert(std::size(names) == kKinds);
        for (unsigned i = 0; i < kKinds; ++i) {
            LOGR("Serial GPU frame=%llu kind=%s segments=%u items=%llu gpu_ms=%.4f",
                 frame_, names[i], segments[i], items_[i], double(elapsed[i]) * 1000.0 / double(frequency_));
        }
        LOGR("Serial GPU frame=%llu complete=%u segments=%u omitted=%u invalid=%u discarded=%u",
             frame_, unsigned(!omitted_ && !invalid && !discarded_), count_, omitted_, invalid, unsigned(discarded_));
        fence_ = 0;
    }
private:
    void Leave() { if (depth_ && !--depth_) Split(); }
    static constexpr UINT kLimit = 512;
    std::array<Kind, kLimit> kinds_{};
    std::array<uint64_t, kKinds> items_{};
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queries_;
    Microsoft::WRL::ComPtr<ID3D12Resource> read_;
    ID3D12GraphicsCommandList* list_ = nullptr;
    uint64_t frame_ = 0, frequency_ = 0, fence_ = 0;
    UINT count_ = 0, omitted_ = 0, depth_ = 0;
    Kind kind_{};
    bool active_ = false, failed_ = false, discarded_ = false;
};
} // namespace gpu
