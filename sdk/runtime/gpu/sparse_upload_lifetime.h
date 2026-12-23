#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <new>
#include <span>
#include <vector>

#include "gpu/sparse_upload_probe.h"

namespace gpu {

struct SparseLifetimeMisses {
    uint64_t eligible_miss_ranges = 0, scanned_ranges = 0, eligible_miss_bytes = 0, scanned_miss_bytes = 0;
    uint64_t limit_excluded_bytes = 0, budget_excluded_bytes = 0, invalid_bytes = 0;
    void Add(const SparseLifetimeMisses& s) {
        eligible_miss_ranges += s.eligible_miss_ranges; scanned_ranges += s.scanned_ranges;
        eligible_miss_bytes += s.eligible_miss_bytes; scanned_miss_bytes += s.scanned_miss_bytes;
        limit_excluded_bytes += s.limit_excluded_bytes; budget_excluded_bytes += s.budget_excluded_bytes;
        invalid_bytes += s.invalid_bytes;
    }
};

// All work is opt-in. A lane writes its own fixed event buffer until the submitting
// owner joins it. Overflow or an omitted raw observer invalidates the capture.
class SparseLifetimeLane {
public:
    enum class Kind : uint8_t { Birth, Write, Conditional, Bounded, All, Unsupported, Unknown, Address, UnboundedBind };
    struct Event { const void* resource; uint64_t lo, hi; Kind kind; };
    static constexpr size_t kCapacity = 16384;
    static constexpr uint32_t kIndexLimit = 32768;

    void Holes(const void* resource, const DrawArgs& a, const ShaderInfo& vs,
               uint32_t min, uint32_t max, uint64_t first, uint64_t end, bool native, uint64_t offset) {
        if (!SparseUploadProbe::Eligible(a, vs, min, max, first, end, native)) return;
        const uint64_t bytes = end - first;
        ++misses_.eligible_miss_ranges;
        misses_.eligible_miss_bytes += bytes;
        if (bytes < 4096 || bytes > SparseUploadProbe::kMaxBytes || a.count > SparseUploadProbe::kMaxIndices) {
            misses_.limit_excluded_bytes += bytes; return;
        }
        if (a.count > kIndexLimit - visits_) { misses_.budget_excluded_bytes += bytes; return; }
        visits_ += a.count;
        const auto result = SparseUploadProbe::VisitHoles(a, min, max, first, end, offset, UINT32_MAX,
            [&](uint64_t physical) { Sample(resource, physical); });
        if (result.valid) {
            ++misses_.scanned_ranges;
            misses_.scanned_miss_bytes += bytes;
            eligible_ += result.unmarked_chunks;
        } else misses_.invalid_bytes += bytes;
    }
    void Sample(const void* resource, uint64_t offset) {
        if (offset % 256) { Invalidate(); return; }
        Add(Kind::Birth, resource, offset, 256);
    }
    void Write(const void* resource, uint64_t offset, uint64_t bytes) { Add(Kind::Write, resource, offset, bytes); }
    void ConditionalWrite(const void* resource, uint64_t offset, uint64_t bytes) {
        Add(Kind::Conditional, resource, offset, bytes);
    }
    void ReadRange(const void* resource, uint64_t offset, uint64_t bytes) { Add(Kind::Bounded, resource, offset, bytes); }
    void ReadAll(const void* resource) { Add(Kind::All, resource, 0, uint64_t(1) << 32); }
    void UnsupportedRead(const void* resource) { Add(Kind::Unsupported, resource, 0, uint64_t(1) << 32); }
    void UnknownRead(const void* resource) { Add(Kind::Unknown, resource, 0, uint64_t(1) << 32); }
    void UnknownAddress(const void* resource) { Add(Kind::Address, resource, 0, uint64_t(1) << 32); }
    bool HasIndexedRoom(size_t runs) const { return !lost_ && runs + 1024 <= kCapacity - count_; }
    void UnboundedBind(const void* resource) { Add(Kind::UnboundedBind, resource, 0, uint64_t(1) << 32); }
    void Invalidate() { lost_ = true; }

private:
    friend class SparseUploadLifetime;
    std::array<Event, kCapacity> events_;
    size_t count_ = 0;
    uint32_t visits_ = 0; // one capture birth frame, across all submissions
    uint64_t eligible_ = 0;
    SparseLifetimeMisses misses_{};
    bool lost_ = false;
    void Add(Kind kind, const void* resource, uint64_t lo, uint64_t size) {
        if (!size || lost_) return;
        constexpr uint64_t end = uint64_t(1) << 32;
        if (!resource || size > end || lo > end - size) { Invalidate(); return; }
        const uint64_t hi = lo + size;
        if (count_) {
            auto& last = events_[count_ - 1];
            const bool merge = kind == Kind::Birth ? lo == last.hi : (last.lo <= hi && lo <= last.hi);
            if (last.kind == kind && last.resource == resource && merge) {
                last.lo = std::min(last.lo, lo);
                last.hi = std::max(last.hi, hi);
                return;
            }
        }
        if (count_ == kCapacity) { Invalidate(); return; }
        events_[count_++] = {resource, lo, hi, kind};
    }
};

class SparseUploadLifetime {
public:
    struct Report : SparseLifetimeMisses {
        bool complete = false;
        uint64_t eligible_blocks = 0, sampled_blocks = 0, cohort_blocks = 0;
        uint64_t unbounded_cohort_blocks = 0, uncertified_blocks = 0;
        uint64_t overwritten_blocks = 0, overwritten_bytes = 0, partial_overwrite_blocks = 0;
        uint64_t dense_overwritten_blocks = 0, dense_overwritten_bytes = 0;
        uint64_t possible_bounded_bytes = 0, possible_unbounded_bytes = 0, inflight_possible_bytes = 0;
        uint64_t computed_bytes = 0, unsupported_bytes = 0, unknown_metadata_bytes = 0, unknown_address_bytes = 0;
        uint64_t superseded_bytes = 0, destroyed_bytes = 0, right_censored_bytes = 0;
    };

    // Call only after a real fence proves all earlier uses of this physical resource
    // retired, before any new open lists reference it. Rewinding a CPU cursor cannot qualify.
    void BeginRetired(const void* cookie) {
        if (!cookie) { Invalidate(); return; }
        auto* r = Find(cookie);
        if (!r) {
            if (resources_ == resources_data_.size()) { Invalidate(); return; }
            r = &resources_data_[resources_++];
            r->cookie = cookie;
        }
        r->cohort = UINT32_MAX;
        r->prior.used = 0;
        r->unbounded = false;
        // Bytes from previous generations remain observed until overwritten.
    }
    void DestroyRetired(const void* cookie) {
        auto* r = Find(cookie);
        if (!r) return;
        Affect(*r, 0, kEnd, Cause::Destroyed);
        r->cookie = nullptr; // a future resource at this address must be certified anew
    }
    void Invalidate() { lost_ = true; }
    void Seal() { sealed_ = true; }

    // One actual command-list submission, all recording lanes joined. CPU writes
    // precede any reads here; prior submissions can still read until BeginRetired.
    // Per-resource writes are single-lane. Supply lists in GPU execution order.
    void Join(std::span<SparseLifetimeLane* const> lanes, bool admit_births) {
        try { JoinAllocating(lanes, admit_births); }
        catch (const std::bad_alloc&) { Invalidate(); }
    }

private:
    void JoinAllocating(std::span<SparseLifetimeLane* const> lanes, bool admit_births) {
        ++group_;
        if (sealed_ && admit_births) Invalidate();
        for (auto* lane : lanes) if (!lane || lane->lost_) Invalidate();
        for (auto* lane : lanes) {
            if (!lane) continue;
            eligible_ += lane->eligible_;
            lane->eligible_ = 0;
            misses_.Add(lane->misses_);
            lane->misses_ = {};
            for (size_t i = 0; !lost_ && i < lane->count_; ++i) {
                const auto& e = lane->events_[i];
                if (e.kind != Kind::Birth && e.kind != Kind::Write && e.kind != Kind::Conditional) continue;
                Resource* r = Find(e.resource);
                if (e.kind == Kind::Birth) {
                    if (!admit_births) { Invalidate(); break; }
                    const uint64_t count = (e.hi - e.lo) / 256;
                    sampled_ += count;
                    if (!r) { uncertified_ += count; continue; }
                }
                if (!r) continue;
                if (r->write_group == group_ && r->writer != lane) { Invalidate(); break; }
                r->write_group = group_; r->writer = lane;
                if (e.kind == Kind::Birth) Add(*r, e.lo, e.hi);
                else Affect(*r, e.lo, e.hi, e.kind == Kind::Write ? Cause::Overwrite : Cause::Superseded);
            }
        }
        for (auto* lane : lanes) {
            if (!lane) continue;
            for (size_t i = 0; !lost_ && i < lane->count_; ++i) {
                const auto& e = lane->events_[i];
                if (e.kind == Kind::Birth || e.kind == Kind::Write || e.kind == Kind::Conditional) continue;
                auto* r = Find(e.resource);
                if (!r) continue;
                if (e.kind == Kind::All || e.kind == Kind::Unsupported || e.kind == Kind::UnboundedBind) {
                    if (!sealed_ && r->cohort != UINT32_MAX) unknown_[r->cohort] = true;
                    r->unbounded = true;
                }
                if (e.kind == Kind::UnboundedBind) continue;
                const auto cause = e.kind == Kind::Bounded ? Cause::Bounded : e.kind == Kind::All ? Cause::Computed :
                    e.kind == Kind::Unsupported ? Cause::Unsupported : e.kind == Kind::Address ? Cause::Address : Cause::Metadata;
                Affect(*r, e.lo, e.hi, cause);
                if (!sealed_) r->prior.Include(e.lo, e.hi);
            }
            lane->count_ = 0;
        }
        for (size_t i = 0; i < resources_; ++i) {
            auto& r = resources_data_[i];
            if (!r.settled) continue;
            std::erase_if(r.indices, [&](uint32_t index) { return !blocks_[index].remaining; });
            r.settled = 0;
        }
    }

public:
    Report GetReport() const {
        Report out;
        static_cast<SparseLifetimeMisses&>(out) = misses_;
        out.complete = sealed_ && !lost_;
        out.eligible_blocks = eligible_; out.sampled_blocks = sampled_; out.uncertified_blocks = uncertified_;
        for (const Block& b : blocks_) {
            if (unknown_[b.cohort]) { ++out.unbounded_cohort_blocks; continue; }
            ++out.cohort_blocks;
            if (!out.complete) { out.right_censored_bytes += 256; continue; }
            const uint32_t writes = b.bytes[Cause::Overwrite];
            out.overwritten_bytes += writes;
            out.overwritten_blocks += writes == 256;
            out.partial_overwrite_blocks += writes != 0 && writes < 256;
            const uint32_t dense = writes + b.bytes[Cause::Superseded];
            out.dense_overwritten_blocks += dense == 256;
            out.dense_overwritten_bytes += dense;
            out.possible_bounded_bytes += b.bytes[Cause::Bounded];
            out.computed_bytes += b.bytes[Cause::Computed];
            out.unsupported_bytes += b.bytes[Cause::Unsupported];
            out.unknown_metadata_bytes += b.bytes[Cause::Metadata];
            out.unknown_address_bytes += b.bytes[Cause::Address];
            out.inflight_possible_bytes += b.bytes[Cause::Inflight];
            out.superseded_bytes += b.bytes[Cause::Superseded];
            out.destroyed_bytes += b.bytes[Cause::Destroyed];
            out.right_censored_bytes += b.remaining;
        }
        out.possible_unbounded_bytes = out.computed_bytes + out.unsupported_bytes + out.unknown_metadata_bytes + out.unknown_address_bytes;
        return out;
    }

private:
    using Kind = SparseLifetimeLane::Kind;
    enum Cause { Overwrite, Bounded, Computed, Unsupported, Metadata, Address, Inflight, Superseded, Destroyed, Causes };
    static constexpr uint64_t kEnd = uint64_t(1) << 32;
    static constexpr size_t kMaxBlocks = 262144;
    struct Block {
        uint64_t lo;
        uint32_t cohort;
        uint16_t remaining = 256;
        std::array<uint64_t, 4> pending = {UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX};
        std::array<uint16_t, Causes> bytes{};
        void Record(uint64_t start, uint64_t end, Cause cause) {
            if (!remaining || end <= lo || start >= lo + 256) return;
            const uint32_t first = uint32_t(std::max(start, lo) - lo);
            const uint32_t last = uint32_t(std::min(end, lo + 256) - lo - 1);
            for (uint32_t w = first / 64; w <= last / 64; ++w) {
                uint64_t mask = pending[w];
                if (w == first / 64) mask &= UINT64_MAX << (first % 64);
                if (w == last / 64) mask &= UINT64_MAX >> (63 - last % 64);
                const auto n = uint16_t(std::popcount(mask));
                bytes[cause] += n;
                remaining -= n;
                pending[w] &= ~mask;
            }
        }
    };
    // Prior, potentially in-flight raw loads. On saturation only expand coverage.
    // A far-away fetch/restart address thus needn't span the region between streams.
    struct Prior {
        struct Range { uint64_t lo, hi; };
        std::array<Range, 64> ranges;
        size_t used = 0;
        auto First(uint64_t lo) const {
            return std::lower_bound(ranges.begin(), ranges.begin() + used, lo,
                [](const Range& candidate, uint64_t address) { return candidate.hi < address; });
        }
        void Include(uint64_t lo, uint64_t hi) {
            size_t at = size_t(First(lo) - ranges.begin());
            if (at < used && ranges[at].lo <= hi) {
                ranges[at].lo = std::min(lo, ranges[at].lo);
                hi = std::max(hi, ranges[at].hi);
                size_t next = at + 1;
                while (next < used && ranges[next].lo <= hi) {
                    hi = std::max(hi, ranges[next].hi);
                    ++next;
                }
                ranges[at].hi = hi;
                if (next != at + 1) {
                    std::move(ranges.begin() + next, ranges.begin() + used, ranges.begin() + at + 1);
                    used -= next - at - 1;
                }
            } else if (used < ranges.size()) {
                std::move_backward(ranges.begin() + at, ranges.begin() + used, ranges.begin() + used + 1);
                ranges[at] = {lo, hi};
                ++used;
            } else if (at && (at == used || lo - ranges[at - 1].hi <= ranges[at].lo - hi)) {
                ranges[at - 1].hi = hi;
            } else {
                ranges[at].lo = lo;
            }
        }
        void Observe(Block& b) const {
            for (auto it = First(b.lo); it != ranges.begin() + used && it->lo < b.lo + 256; ++it)
                b.Record(it->lo, it->hi, Cause::Inflight);
        }
    };
    struct Resource {
        const void* cookie = nullptr;
        uint64_t write_group = 0;
        uint32_t cohort = UINT32_MAX, settled = 0;
        const SparseLifetimeLane* writer = nullptr;
        bool unbounded = false;
        std::vector<uint32_t> indices; // sorted active offsets; release settled entries after each submission
        Prior prior;
    };
    std::array<Resource, 128> resources_data_;
    std::vector<Block> blocks_;
    std::vector<uint8_t> unknown_;
    size_t resources_ = 0, last_ = 0;
    bool sealed_ = false, lost_ = false;
    uint64_t group_ = 0, eligible_ = 0, sampled_ = 0, uncertified_ = 0;
    SparseLifetimeMisses misses_;

    Resource* Find(const void* cookie) {
        if (!cookie || !resources_) return nullptr;
        if (resources_data_[last_].cookie == cookie) return &resources_data_[last_];
        for (size_t i = 0; i < resources_; ++i)
            if (resources_data_[i].cookie == cookie) { last_ = i; return &resources_data_[i]; }
        return nullptr;
    }
    auto Lower(Resource& r, uint64_t lo) {
        return std::lower_bound(r.indices.begin(), r.indices.end(), lo,
            [&](uint32_t i, uint64_t target) { return blocks_[i].lo < target; });
    }
    void Affect(Resource& r, uint64_t lo, uint64_t hi, Cause cause) {
        if (r.indices.size() == r.settled || lo >= hi) return;
        auto it = Lower(r, lo & ~uint64_t(255));
        for (; it != r.indices.end() && blocks_[*it].lo < hi; ++it) {
            auto& b = blocks_[*it];
            if (!b.remaining) continue;
            b.Record(lo, hi, cause);
            r.settled += !b.remaining;
        }
    }
    void Add(Resource& r, uint64_t lo, uint64_t hi) {
        const auto count = size_t((hi - lo) / 256);
        if (count > kMaxBlocks - blocks_.size()) { Invalidate(); return; }
        // A birth is certified only for an actual dense baseline store.
        Affect(r, lo, hi, Cause::Superseded);
        if (r.cohort == UINT32_MAX) {
            r.cohort = uint32_t(unknown_.size());
            unknown_.push_back(r.unbounded);
        }
        const uint32_t start = uint32_t(blocks_.size());
        // Recycled generations may overlap live older watches. Merge new sorted
        // offsets with that suffix; most uploads simply append to this resource.
        const size_t before = r.indices.size();
        const size_t first = before && blocks_[r.indices.back()].lo > lo
            ? size_t(Lower(r, lo) - r.indices.begin()) : before;
        for (uint32_t i = 0; i < count; ++i) {
            blocks_.push_back({lo + uint64_t(i) * 256, r.cohort});
            auto& b = blocks_.back();
            r.prior.Observe(b);
            r.settled += !b.remaining;
            r.indices.push_back(start + i);
        }
        if (first != before)
            std::inplace_merge(r.indices.begin() + first, r.indices.begin() + before, r.indices.end(),
                [&](uint32_t a, uint32_t b) { return blocks_[a].lo < blocks_[b].lo; });
    }
};
}
