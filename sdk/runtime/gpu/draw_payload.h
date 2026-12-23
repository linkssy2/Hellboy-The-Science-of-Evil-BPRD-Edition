#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>

namespace gpu {

// Big captures are rare per draw, but over time the command LIFO gives
// almost every command a big allocation. Keep empty storage by size instead.
// Draw identities and vertex contents are never shared between commands.
class PayloadBlocks {
    friend class DrawPayload;
    static constexpr size_t kMin = 32 * 1024, kMax = 4 * 1024 * 1024;
    using Bytes = std::unique_ptr<uint8_t[]>;
    struct Bin { std::array<Bytes, 1024> blocks; size_t count = 0; };
    std::array<Bin, std::bit_width(kMax / kMin)> bins_;
    std::mutex lock_;
public:
    static constexpr size_t kBudget = 384 * 1024 * 1024;
    struct Stats { size_t retained = 0, hits = 0, misses = 0, dropped = 0; };
    Stats Read() { std::lock_guard lock(lock_); return stats_; }
private:
    Stats stats_;
    Bytes Acquire(size_t capacity) {
        {
            std::lock_guard lock(lock_);
            auto& bin = bins_[std::countr_zero(capacity / kMin)];
            if (bin.count) {
                ++stats_.hits;
                stats_.retained -= capacity;
                return std::move(bin.blocks[--bin.count]);
            }
            ++stats_.misses;
        }
        return Bytes(new uint8_t[capacity]);
    }
    void Return(Bytes bytes, size_t capacity) {
        std::lock_guard lock(lock_);
        auto& bin = bins_[std::countr_zero(capacity / kMin)];
        if (bin.count == bin.blocks.size() || capacity > kBudget - stats_.retained) {
            ++stats_.dropped;
            return;
        }
        bin.blocks[bin.count++] = std::move(bytes);
        stats_.retained += capacity;
    }
};

// Private command storage, not a preserving byte vector. After EnsureForOverwrite, the producer must write
// the entire active extent before publishing any pointer into it. Growth neither initializes nor copies bytes.
// CopyDraw and SetGammaRamp satisfy that contract; borrowed guest buffers never use this allocation.
class DrawPayload {
public:
    DrawPayload() = default;
    DrawPayload(const DrawPayload&) = delete;
    DrawPayload& operator=(const DrawPayload&) = delete;
    DrawPayload(DrawPayload&& other) noexcept { Swap(other); }
    DrawPayload& operator=(DrawPayload&& other) noexcept {
        if (this != &other) { Reset(); Swap(other); }
        return *this;
    }

    uint8_t* data() noexcept { return slice_ ? slice_ : bytes_.get(); }
    const uint8_t* data() const noexcept { return slice_ ? slice_ : bytes_.get(); }
    size_t size() const noexcept { return size_; }
    // CopyDraw may write indices straight into data() when capacity is sufficient.
    // A parent slice is never writable private storage, even with a buffer parked behind it.
    size_t capacity() const noexcept { return slice_ ? 0 : capacity_; }
    size_t PrivateCapacity() const noexcept { return capacity_ + (parked_capacity_ == SIZE_MAX ? 0 : parked_capacity_); }
    bool empty() const noexcept { return size_ == 0; }
    bool IsSlice() const noexcept { return slice_ != nullptr; }
    void SetSlice(std::span<uint8_t> bytes) noexcept {
        if (bytes.empty()) { Reset(); return; }
        // Keep the allocation across alternating private and arena-backed draws.
        // Retire clears the view before charging or trimming the private capacity.
        slice_ = bytes.data();
        size_ = bytes.size();
    }
    void ClearSlice() noexcept {
        if (slice_) { slice_ = nullptr; size_ = 0; }
    }

    // Only called after the last reading worker has finished or a replacement
    // allocation has succeeded. Restore the small per-command allocation.
    bool ReturnBlock(PayloadBlocks& pool) {
        if (parked_capacity_ == SIZE_MAX) return false;
        pool.Return(std::move(bytes_), capacity_);
        bytes_ = std::move(parked_);
        capacity_ = std::exchange(parked_capacity_, SIZE_MAX);
        slice_ = nullptr;
        size_ = 0;
        return true;
    }

    void EnsureForOverwrite(size_t size, PayloadBlocks* pool = nullptr) {
        constexpr size_t maximum = size_t(std::numeric_limits<ptrdiff_t>::max());
        if (size > maximum) throw std::length_error("draw payload too large");
        if (size > capacity_) {
            if (pool && size >= PayloadBlocks::kMin && size <= PayloadBlocks::kMax) {
                const size_t capacity = std::bit_ceil(size);
                try {
                    auto block = pool->Acquire(capacity);
                    ReturnBlock(*pool);
                    parked_ = std::move(bytes_);
                    parked_capacity_ = capacity_;
                    bytes_ = std::move(block);
                    capacity_ = capacity;
                    slice_ = nullptr;
                    size_ = size;
                    return;
                } catch (const std::bad_alloc&) {
                    // The exact request may still fit even when the rounded block didn't.
                }
            }
            // Match the host vector's geometric capacity policy and overflow handling. Allocate first, so a
            // failed growth leaves the previous pointer, bytes, size and capacity intact.
            const size_t grown = capacity_ > maximum - capacity_ / 2 ? maximum : capacity_ + capacity_ / 2;
            const size_t capacity = std::max(size, grown);
            std::unique_ptr<uint8_t[]> replacement(new uint8_t[capacity]);
            parked_.reset();
            parked_capacity_ = SIZE_MAX;
            bytes_ = std::move(replacement);
            capacity_ = capacity;
        }
        slice_ = nullptr;
        size_ = size;
    }

    void Reset() noexcept {
        bytes_.reset();
        parked_.reset();
        parked_capacity_ = SIZE_MAX;
        slice_ = nullptr;
        size_ = capacity_ = 0;
    }

private:
    void Swap(DrawPayload& other) noexcept {
        bytes_.swap(other.bytes_);
        parked_.swap(other.parked_);
        std::swap(parked_capacity_, other.parked_capacity_);
        std::swap(size_, other.size_);
        std::swap(capacity_, other.capacity_);
        std::swap(slice_, other.slice_);
    }
    std::unique_ptr<uint8_t[]> bytes_;
    uint8_t* slice_ = nullptr;  // parent-owned arena; never freed or retained by this object
    size_t size_ = 0, capacity_ = 0;
    std::unique_ptr<uint8_t[]> parked_;
    size_t parked_capacity_ = SIZE_MAX;
};

}  // namespace gpu
