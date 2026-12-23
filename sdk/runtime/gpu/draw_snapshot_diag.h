#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <utility>

namespace gpu {

// Diagnostic evidence only: these private copies never supply a draw's data.
class DrawCopyDiagnostics {
public:
    static constexpr size_t kSlots = 16;
    static constexpr size_t kMaxRange = 512 * 1024;
    static constexpr uint64_t kMaxProbes = 128;
    static constexpr uint64_t kMaxWork = 64 * 1024 * 1024;
    struct Totals {
        uint64_t captures = 0, borrowed = 0, indices = 0, streams = 0, narrowed = 0, ranges = 0;
        uint64_t probes = 0, matches = 0, mutations = 0, misses = 0, evictions = 0;
        uint64_t matched_bytes = 0, work_bytes = 0, oversized = 0, budget_skips = 0, allocation_failures = 0;
        uint64_t resizes = 0, initialized_bytes = 0, reallocations = 0, relocated_logical_bytes = 0;
    } totals;

    void Begin(bool borrowed, size_t indices) {
        ++totals.captures;
        if (borrowed) ++totals.borrowed;
        else totals.indices += indices;
    }

    // Called only after successful overwrite-storage growth. No bytes are initialized or relocated;
    // keep those existing counters zero rather than reporting operations this storage no longer performs.
    void Grew(size_t, size_t old_capacity, size_t size) {
        ++totals.resizes;
        if (size > old_capacity) {
            ++totals.reallocations;
        }
    }

    void Stream(const uint8_t* original, const uint8_t* owned, size_t bytes, size_t narrowed) {
        totals.streams += bytes;
        totals.narrowed += narrowed;
        if (!bytes) return;
        ++totals.ranges;
        if (bytes > kMaxRange) { ++totals.oversized; return; }
        // Reserve enough work for both a full comparison and replacement copy.
        if (totals.probes >= kMaxProbes || 2 * bytes > kMaxWork - totals.work_bytes) {
            ++totals.budget_skips;
            return;
        }
        ++totals.probes;
        auto& entry = entries_[Slot(original, bytes)];
        const bool same_range = entry.source == original && entry.size == bytes;
        if (same_range) {
            totals.work_bytes += bytes;
            if (std::memcmp(entry.bytes.get(), owned, bytes) == 0) {
                ++totals.matches;
                totals.matched_bytes += bytes;
                return;
            }
            ++totals.mutations;
        } else {
            ++totals.misses;
            if (entry.size) ++totals.evictions;
        }
        if (bytes > entry.capacity) {
            try {
                // No value initialization immediately before the complete copy.
                std::unique_ptr<uint8_t[]> replacement(new uint8_t[bytes]);
                entry.bytes = std::move(replacement);
                entry.capacity = bytes;
            } catch (const std::bad_alloc&) {
                ++totals.allocation_failures;
                return;
            }
        }
        std::memcpy(entry.bytes.get(), owned, bytes);
        totals.work_bytes += bytes;
        entry.source = original;
        entry.size = bytes;
    }

    void ResetWindow() { totals = {}; }
    size_t RetainedBytes() const {
        size_t bytes = 0;
        for (const auto& entry : entries_) bytes += entry.capacity;
        return bytes;
    }

private:
    static size_t Slot(const uint8_t* source, size_t bytes) {
        uint64_t h = uintptr_t(source) ^ (uint64_t(bytes) * 0x9E3779B185EBCA87ull);
        h ^= h >> 32;
        h ^= h >> 16;
        return size_t(h) & (kSlots - 1);
    }
    struct Entry {
        const uint8_t* source = nullptr;  // key only; never dereferenced
        size_t size = 0, capacity = 0;
        std::unique_ptr<uint8_t[]> bytes;
    };
    std::array<Entry, kSlots> entries_;
};

}  // namespace gpu
