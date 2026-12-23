#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace gpu {

// The producer holds a block through replay. Backends may pin it independently
// until their GPU submissions retire, even after the arena itself is rewound.
struct CaptureMapping {
    uint8_t* data = nullptr;
    size_t capacity = 0;
    uint32_t tail_padding = 0;
    bool Fits(size_t offset, size_t bytes) const noexcept {
        return data && offset <= capacity && bytes <= capacity - offset && tail_padding <= capacity - offset - bytes;
    }
    uint8_t* AppendPadded(size_t& offset, size_t bytes) const noexcept {
        auto* start = data + offset;
        if (tail_padding) std::memset(start + bytes, 0, tail_padding);
        offset += bytes + tail_padding;
        return start;
    }
};

struct StaticMeshStorage;
struct StaticIndexStorage;
struct CaptureSource {
    virtual std::shared_ptr<CaptureMapping> AcquireMapping() = 0;
    virtual void PublishMeshes(bool) noexcept {}
    bool allow_static = true;
    bool full_static_pool = false;
    bool map_city_streams = false;
    mutable std::atomic<bool> proof_failed{false};
    // Producer-only. The lifetime is tied to this device, never to a recycled guest address.
    std::shared_ptr<StaticMeshStorage> meshes;
    std::shared_ptr<StaticIndexStorage> city_indices;
};

// One owned TileReplay capture. Appending never moves earlier slices; only the
// completed parent may rewind it, after all children and render workers finish.
class CaptureArena {
public:
    static constexpr size_t kBlockBytes = 4 * 1024 * 1024;
    explicit CaptureArena(size_t block_bytes = kBlockBytes) : block_bytes_(std::max<size_t>(block_bytes, 1)) {}
    CaptureArena(const CaptureArena&) = delete;
    CaptureArena& operator=(const CaptureArena&) = delete;

    void SetSource(CaptureSource* source) { source_ = source; }
    CaptureSource* Source() const noexcept { return source_; }
    // Static blocks are read-only for the arena. Never append through a retained reference.
    void Retain(const std::shared_ptr<CaptureMapping>& block, size_t high_water, size_t bytes) {
        if (bytes > SIZE_MAX - used_) throw std::length_error("capture arena too large");
        for (auto& slice : retained_) if (slice.mapping == block) {
            slice.used = std::max(slice.used, high_water);
            used_ += bytes;
            return;
        }
        retained_.push_back({block, high_water});
        used_ += bytes;
    }
    std::span<uint8_t> AppendStream(size_t bytes, uint32_t stride) {
        const bool skin = stride == 24 && source_ && source_->allow_static && source_->full_static_pool &&
                          bytes >= 4096 && bytes <= 128 * 1024 && bytes % 24 == 0;
        // The expanded world pool can hold the smaller city strips even when
        // their source is virtual and ineligible for physical write tracking.
        const bool city = source_ && source_->map_city_streams && (stride == 28 || stride == 36) &&
                          bytes >= 4096 && bytes <= (2u << 20) && bytes % 4 == 0;
        if (!skin && !city && (!source_ || stride != 28 || bytes < 128 * 1024 || bytes > (8u << 20) || bytes % 4))
            return Append(bytes);
        if (mapped_.empty() || !mapped_.back().mapping->Fits(mapped_.back().used, bytes)) {
            // Skin captures can open the first block, but never request an additional one.
            if (skin && !mapped_.empty()) return Append(bytes);
            auto block = source_->AcquireMapping();
            if (!block || !block->Fits(0, bytes)) return Append(bytes);
            mapped_.push_back({std::move(block), 0});
        }
        auto& block = mapped_.back();
        auto slice = std::span(block.mapping->AppendPadded(block.used, bytes), bytes);
        used_ += bytes;
        return slice;
    }

    std::span<uint8_t> Append(size_t bytes) {
        constexpr size_t maximum = size_t(std::numeric_limits<ptrdiff_t>::max());
        if (bytes > maximum || bytes > maximum - used_) throw std::length_error("capture arena too large");
        if (!bytes) return {};
        for (size_t i = current_; i < blocks_.size(); ++i) {
            auto& block = blocks_[i];
            if (bytes > block.capacity - block.used) continue;
            auto result = std::span(block.bytes.get() + block.used, bytes);
            block.used += bytes;
            used_ += bytes;
            current_ = i;
            return result;
        }
        const size_t capacity = std::max(bytes, block_bytes_);
        if (capacity > maximum - capacity_) throw std::length_error("capture arena capacity too large");
        // Neither allocation nor vector growth may change an existing slice or
        // commit accounting. A failed append can fall back to private storage.
        Block next{std::unique_ptr<uint8_t[]>(new uint8_t[capacity]), capacity, bytes};
        blocks_.push_back(std::move(next));
        current_ = blocks_.size() - 1;
        capacity_ += capacity;
        used_ += bytes;
        ++allocations_;
        return {blocks_.back().bytes.get(), bytes};
    }
    void Rewind() noexcept {
        mapped_.clear();
        retained_.clear();
        source_ = nullptr;
        for (auto& block : blocks_) block.used = 0;
        current_ = used_ = 0;
    }
    size_t Capacity() const noexcept { return capacity_; }
    size_t Used() const noexcept { return used_; }
    size_t Blocks() const noexcept { return blocks_.size(); }
    size_t Allocations() const noexcept { return allocations_; }
    bool Contains(const uint8_t* data, size_t bytes) const noexcept {
        if (!data) return false;
        const uintptr_t at = reinterpret_cast<uintptr_t>(data);
        for (const auto* slices : {&mapped_, &retained_})
            for (const auto& block : *slices) {
                const uintptr_t base = reinterpret_cast<uintptr_t>(block.mapping->data);
                if (at >= base && at - base <= block.used && bytes <= block.used - (at - base)) return true;
            }
        for (const auto& block : blocks_) {
            const uintptr_t base = reinterpret_cast<uintptr_t>(block.bytes.get());
            if (at >= base && at - base <= block.used && bytes <= block.used - (at - base)) return true;
        }
        return false;
    }

private:
    struct MappedSlice { std::shared_ptr<CaptureMapping> mapping; size_t used; };
    std::vector<MappedSlice> mapped_, retained_;
    CaptureSource* source_ = nullptr;
    struct Block { std::unique_ptr<uint8_t[]> bytes; size_t capacity, used; };
    std::vector<Block> blocks_;
    size_t block_bytes_, current_ = 0, capacity_ = 0, used_ = 0, allocations_ = 0;
};

// Separate from the Command LIFO. Callers hold the queue lock; active arenas are
// not limited by this budget. A large replay always completes before release.
class CaptureArenaPool {
public:
    static constexpr size_t kRetainedBudget = size_t{512} * 1024 * 1024;
    std::unique_ptr<CaptureArena> Acquire() {
        if (free_.empty()) return std::make_unique<CaptureArena>();
        auto arena = std::move(free_.back());
        free_.pop_back();
        retained_ -= arena->Capacity();
        return arena;
    }
    void Retire(std::unique_ptr<CaptureArena> arena, size_t budget = kRetainedBudget) noexcept {
        if (!arena) return;
        arena->Rewind();
        const size_t capacity = arena->Capacity();
        if (!capacity || retained_ >= budget || capacity > budget - retained_) return;
        try {
            free_.push_back(std::move(arena));
            retained_ += capacity;
        } catch (const std::bad_alloc&) {
            // Retention is optional; failure cannot lose a live capture.
        }
    }
    size_t Capacity() const noexcept { return retained_; }
    size_t Count() const noexcept { return free_.size(); }
private:
    std::vector<std::unique_ptr<CaptureArena>> free_;
    size_t retained_ = 0;
};

}  // namespace gpu
