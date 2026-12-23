#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include "gpu/state.h"

namespace gpu {
// Lane-local immutable allocations. Keys are filters; actual source intervals,
// resource, epoch and current raw descriptor extent authorize every hit.
class ContainedUploads {
public:
    struct Entry {
        uint64_t parent = 0, epoch = 0;
        uintptr_t source = 0;
        uint64_t first = 0, end = 0, offset = 0;
        const void* resource = nullptr;
        uint32_t stride = 0;
    };
    static uint64_t Hash(uint64_t parent, uintptr_t source, uint64_t first, uint32_t stride) {
        uint64_t hash = uint64_t(source) - first;
        hash ^= parent * 0x9e3779b97f4a7c15ull;
        return (hash ^ stride) * 0xbf58476d1ce4e5b9ull;
    }
    Entry& Slot(uint64_t parent, uintptr_t source, uint64_t first, uint32_t stride) {
        return entries_[Hash(parent, source, first, stride) >> 52];
    }
    static bool Offset(const Entry& entry, uint64_t parent, uintptr_t source,
                       uint64_t first, uint64_t end, uint32_t stride, uint64_t epoch,
                       const void* resource, uint64_t extent, uint64_t& result, bool allow_equal = false) {
        if (!parent || entry.parent != parent || entry.epoch != epoch || entry.resource != resource ||
            !resource || entry.stride != stride || first < entry.first || end > entry.end || first >= end ||
            (!allow_equal && entry.first == first && entry.end == end) || source < entry.source ||
            source - entry.source != first - entry.first || entry.end <= entry.first ||
            entry.offset > extent || entry.end - entry.first > extent - entry.offset) return false;
        const uint64_t offset = entry.offset + (first - entry.first);
        if (offset % 16 || offset > UINT32_MAX || end - first > UINT32_MAX - offset) return false;
        result = offset;
        return true;
    }
    // UploadIndices ignores strip cuts in its min/max. A cut processed as a
    // vertex can reach outside those bounds. This path accepts known clean IDs.
    static bool CleanIndices(const DrawArgs& a) {
        if (!a.indices) {
            if (!a.count) return false;
            const uint64_t last = uint64_t(a.start) + a.count - 1;
            return last < UINT32_MAX && (a.start > 0xffffu || last < 0xffffu);
        }
        if (a.index32) return false;
        for (uint32_t i = 0; i < a.count; ++i) {
            uint16_t index;
            std::memcpy(&index, a.indices + size_t(i) * 2, 2);
            if (index == 0xffffu) return false;
        }
        return true;
    }
    static bool FitsFetches(const DrawArgs& a, const ShaderInfo& vs, const StreamFetch& sf,
                            uint32_t min, uint32_t max, uint64_t first, uint64_t end, bool full_raw_load = false) {
        const uint32_t stride = sf.fetch.stride;
        const int64_t low = int64_t(min) + a.base_vertex, high = int64_t(max) + a.base_vertex;
        if (stride < 4 || stride % 4 || high < low || low < 0 || high >= (1 << 23) ||
            uint64_t(low) * stride < first || (uint64_t(high) + 1) * stride > end) return false;
        for (size_t k = 0; k < vs.fetches.size(); ++k) {
            const auto& alias = a.streams[k];
            if (alias.data != sf.data) continue;
            if (vs.fetches[k].anywhere) return false;
            if (alias.fetch.stride != stride) continue;
            const auto& fetch = alias.fetch;
            uint32_t bytes = 0;
            switch (fetch.format & 63) {
                case 6: case 7: case 16: case 17: case 25: case 31: case 33: case 36: bytes = 4; break;
                case 26: case 32: case 34: case 37: bytes = 8; break;
                case 57: bytes = 12; break;
                case 35: case 38: bytes = 16; break;
                default: return false;
            }
            if (fetch.address % 4 || bytes > stride || fetch.address > stride - bytes ||
                first < alias.first || end > alias.size) return false;
            // The shadow trial requires all four DWORD loads in VertexFetch to remain inside the copy.
            if (full_raw_load && uint64_t(high) * stride + fetch.address + 16 > end) return false;
        }
        return true;
    }
private:
    std::array<Entry, 4096> entries_{};
};

// A worker publishes actual immutable uploads only after validating the complete draw.
class LaneVertexUploads {
    using Entry = ContainedUploads::Entry;
    struct Stored { Entry range; uint64_t extent; };
    struct Set {
        std::array<Stored, 4> ways{};
        uint64_t batch = 0;
        unsigned count = 0, next = 0;
    };
    std::array<Set, 64> sets_{};
    std::array<Stored, 32> pending_{};
    size_t pending_count_ = 0;
    uint64_t batch_ = 1;

    static size_t Slot(uint64_t parent, uintptr_t source, uint64_t first, uint32_t stride) {
        return ContainedUploads::Hash(parent, source, first, stride) >> 58;
    }
public:
    void BeginBatch() {
        pending_count_ = 0;
        if (++batch_ == 0) {
            for (auto& set : sets_) set.batch = 0;
            batch_ = 1;
        }
    }
    bool Find(uint64_t parent, uintptr_t source, uint64_t first, uint64_t end, uint32_t stride,
              uint64_t epoch, const void* resource, uint64_t extent, uint64_t& offset) const {
        if (end <= first || end - first > UINTPTR_MAX - source || extent > uint64_t(UINT32_MAX) + 1) return false;
        const Set& set = sets_[Slot(parent, source, first, stride)];
        if (set.batch != batch_) return false;
        for (unsigned i = 0; i < set.count; ++i) {
            const auto& stored = set.ways[i];
            if (stored.extent == extent && ContainedUploads::Offset(stored.range, parent, source, first, end,
                    stride, epoch, resource, extent & ~uint64_t(3), offset, true)) return true;
        }
        return false;
    }
    void Copied(const Entry& entry, uint64_t extent) {
        const uint64_t raw_bytes = extent & ~uint64_t(3);
        if (pending_count_ == pending_.size() || !entry.parent || !entry.source || !entry.resource ||
            !entry.epoch || !entry.stride || entry.end <= entry.first || entry.end - entry.first > UINTPTR_MAX - entry.source ||
            extent > uint64_t(UINT32_MAX) + 1 || entry.offset > raw_bytes || entry.end - entry.first > raw_bytes - entry.offset) return;
        pending_[pending_count_++] = {entry, extent};
    }
    void EndDraw(bool valid) {
        if (valid) for (size_t i = 0; i < pending_count_; ++i) {
            const Entry& entry = pending_[i].range;
            Set& set = sets_[Slot(entry.parent, entry.source, entry.first, entry.stride)];
            if (set.batch != batch_) { set.batch = batch_; set.count = set.next = 0; }
            set.ways[set.next] = pending_[i];
            set.next = (set.next + 1) % set.ways.size();
            if (set.count < set.ways.size()) ++set.count;
        }
        pending_count_ = 0;
    }
};
}
