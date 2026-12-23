#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "gpu/shaders.h"

namespace gpu {

// Each recording lane owns its table for one survey frame. Only the owner reads across
// lanes after the jobs join. A whole-draw cache hit may bind another lane's resource.
class SparseUploadObservers {
public:
    static constexpr size_t kCapacity = 64;
    struct Report {
        bool complete = false, overflow = false, interrupted = false;
        uint64_t binds = 0, unbounded_binds = 0, hole_bytes = 0;
        uint64_t on_unbounded_bytes = 0, without_unbounded_bytes = 0;
        uint32_t candidate_resources = 0, unbounded_resources = 0;
    };

    void Bind(const void* resource, const ShaderInfo& vs, bool uncertain_path = false) {
        ++binds_;
        // Lack of this hazard only describes bindings in this frame. A direct fetch
        // may still exceed its logical span or reuse a range for different vertices.
        bool unbounded = uncertain_path || vs.unknown || vs.memexport || vs.fetch_anywhere ||
                         (!vs.fetches.empty() && !vs.straight_vertex_flow);
        for (const auto& fetch : vs.fetches) unbounded |= fetch.anywhere;
        if (!resource && !vs.fetches.empty()) interrupted_ = true;
        if (!unbounded) return;
        ++unbounded_binds_;
        if (auto* e = Get(resource)) e->unbounded = true;
    }
    void AddHoles(const void* resource, uint64_t bytes) {
        if (!bytes) return;
        hole_bytes_ += bytes;
        if (auto* e = Get(resource)) e->holes += bytes;
    }
    void Invalidate() { interrupted_ |= binds_ != 0 || hole_bytes_ != 0; }

    static Report Summarize(std::span<const SparseUploadObservers* const> lanes) {
        Report r;
        for (const auto* lane : lanes) {
            if (!lane) { r.interrupted = true; continue; }
            r.binds += lane->binds_;
            r.unbounded_binds += lane->unbounded_binds_;
            r.hole_bytes += lane->hole_bytes_;
            r.overflow |= lane->overflow_;
            r.interrupted |= lane->interrupted_;
        }
        if (r.interrupted || r.overflow || lanes.empty() || !r.binds) return r;
        r.complete = true;
        for (size_t i = 0; i < lanes.size(); ++i) {
            const auto* lane = lanes[i];
            for (size_t j = 0; j < lane->used_; ++j) {
                const auto& candidate = lane->entries_[j];
                if (!candidate.holes) continue;
                bool counted = false, unbounded = candidate.unbounded;
                for (size_t k = 0; k < lanes.size(); ++k) {
                    if (k == i) continue;
                    if (const auto* other = lanes[k]->Find(candidate.resource)) {
                        unbounded |= other->unbounded;
                        counted |= k < i && other->holes != 0;
                    }
                }
                if (!counted) {
                    ++r.candidate_resources;
                    if (unbounded) ++r.unbounded_resources;
                }
                if (unbounded) r.on_unbounded_bytes += candidate.holes;
                else r.without_unbounded_bytes += candidate.holes;
            }
        }
        return r;
    }

private:
    struct Entry { const void* resource; uint64_t holes; bool unbounded; };
    std::array<Entry, kCapacity> entries_{};
    size_t used_ = 0, last_ = 0;
    bool overflow_ = false, interrupted_ = false;
    uint64_t binds_ = 0, unbounded_binds_ = 0, hole_bytes_ = 0;

    Entry* Get(const void* resource) {
        if (!resource) { interrupted_ = true; return nullptr; }
        if (used_ && entries_[last_].resource == resource) return &entries_[last_];
        for (size_t i = 0; i < used_; ++i) {
            if (entries_[i].resource == resource) { last_ = i; return &entries_[i]; }
        }
        if (used_ == kCapacity) { overflow_ = true; return nullptr; }
        last_ = used_++;
        entries_[last_].resource = resource;
        return &entries_[last_];
    }
    const Entry* Find(const void* resource) const {
        for (size_t i = 0; i < used_; ++i)
            if (entries_[i].resource == resource) return &entries_[i];
        return nullptr;
    }
};
}
