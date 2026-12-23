#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include "gpu/contained_upload.h"

namespace gpu {
// Optional metadata-only probe. Workers append privately; only their joined
// owner analyzes/publishes. Pointer values are identities and are never read.
class ParentUploadProbe {
public:
    static constexpr size_t kLanes = 8, kDraws = 128, kRanges = 512, kDrawRanges = 32;
    static constexpr size_t kEntries = 8192, kWays = 4;
    static constexpr size_t kLookback = 64;
    struct Key {
        uint64_t parent = 0;
        uintptr_t source = 0;
        uint64_t first = 0, end = 0;
        uint32_t stride = 0;
        bool operator==(const Key&) const = default;
    };
    struct Range {
        Key key;
        uintptr_t resource = 0;
        uint64_t extent = 0, offset = 0;
        bool copied = false, enclosing = false, fetch_safe = false, limited = false;
        uint64_t epoch = 0;
        uint64_t Bytes() const { return key.end - key.first; }
    };
    struct Draw {
        uint64_t parent = 0, child = 0, copied = 0;
        size_t first = 0, count = 0;
        bool valid = true, prior = false;
    };
    struct Stats {
        uint64_t sampled = 0, recorded = 0, skipped = 0, skipped_bytes = 0;
        uint64_t copied_draws = 0, copied_bytes = 0;
        uint64_t copied_ranges = 0, union_bytes = 0, lane_union_bytes = 0;
        uint64_t enclosing_ranges = 0, enclosing_bytes = 0, safe_ranges = 0, safe_bytes = 0;
        uint64_t limited_ranges = 0, limited_bytes = 0;
        uint64_t prior_span_bytes = 0, prior_draws = 0, prior_bytes = 0;
        uint64_t split_draws = 0, partial_draws = 0;
        uint64_t concurrent_draws = 0, concurrent_bytes = 0;
        uint64_t evictions = 0, invalidations = 0, joins = 0;
    };
    struct Lane {
        std::array<Draw, kDraws> draws{};
        std::array<Range, kRanges> ranges{};
        size_t draw_count = 0, range_count = 0;
        uint64_t sampled = 0, skipped = 0, skipped_bytes = 0;
        Draw current;
        bool active = false;
        void Begin(uint64_t parent, uint64_t child) {
            active = ParentUploadProbe::Sampled(parent) && child;
            if (!active) return;
            ++sampled;
            current = {parent, child, 0, range_count, 0, draw_count < kDraws, false};
        }
        Range* Add(uintptr_t source, uint64_t first, uint64_t end, uint32_t stride,
                   uintptr_t resource, uint64_t extent, uint64_t offset, bool copied, uint64_t epoch = 0) {
            if (!active) return nullptr;
            const uint64_t bytes = end >= first ? end - first : 0;
            if (copied) current.copied += bytes;
            if (!current.valid) return nullptr;
            if (!source || !resource || !bytes || !stride || bytes > UINTPTR_MAX - source ||
                offset > extent || bytes > extent - offset || current.count == kDrawRanges || range_count == kRanges) {
                current.valid = false;
                return nullptr;
            }
            Range& r = ranges[range_count++];
            r = {{current.parent, source, first, end, stride}, resource, extent, offset, copied};
            r.epoch = epoch;
            ++current.count;
            return &r;
        }
        // Earlier completed draws in this lane and batch only. A successful hypothetical hit
        // would not produce a new allocation. Never count that range as a subsequent source.
        bool EarlierAllocation(Range& r) const {
            // The raw descriptor counts DWORDs; shader fetch constants retain only a 32-bit byte offset.
            if (!r.copied || !r.epoch || r.extent > uint64_t(UINT32_MAX) + 1) return false;
            const size_t begin = current.first > kLookback ? current.first - kLookback : 0;
            for (size_t i = current.first; i > begin;) {
                const Range& prev = ranges[--i];
                if (!prev.copied || prev.fetch_safe || prev.extent != r.extent) continue;
                const auto& pk = prev.key;
                const ContainedUploads::Entry entry{pk.parent, prev.epoch, pk.source, pk.first, pk.end,
                    prev.offset, reinterpret_cast<const void*>(prev.resource), pk.stride};
                uint64_t offset;
                if (ContainedUploads::Offset(entry, r.key.parent, r.key.source, r.key.first, r.key.end, r.key.stride,
                        r.epoch, reinterpret_cast<const void*>(r.resource), r.extent & ~uint64_t(3), offset, true)) {
                    r.enclosing = true;
                    return true;
                }
            }
            r.limited = begin != 0;
            return false;
        }
        void End(bool valid) {
            if (!active) return;
            active = false;
            if (!valid || !current.valid || !current.count) {
                range_count = current.first;
                ++skipped;
                skipped_bytes += current.copied;
            } else draws[draw_count++] = current;
        }
    };
    struct Scope {
        Lane* lane = nullptr;
        ~Scope() { if (lane) lane->End(false); }
        void End(bool valid) { if (lane) lane->End(valid); lane = nullptr; }
    };
    std::array<Lane, kLanes> lanes{};
    static bool Sampled(uint64_t parent) {
        return parent && (((parent ^ (parent >> 32)) * 0x9E3779B97F4A7C15ull) >> 58) == 0;
    }
    void Invalidate() {
        if (++generation_ == 0) {
            for (auto& entry : entries_) entry.generation = 0;
            generation_ = 1;
        }
        ++stats_.invalidations;
        // Production invokes this only with no recording workers active.
        for (auto& lane : lanes) Reset(lane);
    }
    void Join() {
        ++stats_.joins;
        if (++batch_ == 0) { Invalidate(); batch_ = 1; }
        size_t copied_count = 0;
        // All prior lookups precede this batch's publication. Worker completion
        // order cannot turn concurrent copies into an earlier-batch opportunity.
        for (size_t owner = 1; owner < kLanes; ++owner) {
            Lane& lane = lanes[owner];
            stats_.sampled += lane.sampled;
            stats_.skipped += lane.skipped;
            stats_.skipped_bytes += lane.skipped_bytes;
            stats_.recorded += lane.draw_count;
            for (size_t i = 0; i < lane.draw_count; ++i) {
                Draw& draw = lane.draws[i];
                if (!draw.copied) continue;
                ++stats_.copied_draws;
                stats_.copied_bytes += draw.copied;
                for (size_t j = 0; j < draw.count; ++j) {
                    const Range& range = lane.ranges[draw.first + j];
                    if (!range.copied) continue;
                    copied_[copied_count++] = {&range, owner};
                    if (range.enclosing) { ++stats_.enclosing_ranges; stats_.enclosing_bytes += range.Bytes(); }
                    if (range.fetch_safe) { ++stats_.safe_ranges; stats_.safe_bytes += range.Bytes(); }
                    if (range.limited) { ++stats_.limited_ranges; stats_.limited_bytes += range.Bytes(); }
                }
                const auto match = Match(lane, draw, owner, false);
                stats_.prior_span_bytes += match.span_bytes;
                draw.prior = match.whole;
                if (match.whole) { ++stats_.prior_draws; stats_.prior_bytes += draw.copied; }
                else if (match.all) ++stats_.split_draws;
                else if (match.any) ++stats_.partial_draws;
            }
        }
        if (copied_count) MeasureUnion(copied_count);
        for (size_t owner = 1; owner < kLanes; ++owner) {
            const Lane& lane = lanes[owner];
            for (size_t i = 0; i < lane.range_count; ++i) Publish(lane.ranges[i], owner);
        }
        for (size_t owner = 1; owner < kLanes; ++owner) {
            Lane& lane = lanes[owner];
            for (size_t i = 0; i < lane.draw_count; ++i) {
                const Draw& draw = lane.draws[i];
                if (draw.copied && !draw.prior && Match(lane, draw, owner, true).whole) {
                    ++stats_.concurrent_draws;
                    stats_.concurrent_bytes += draw.copied;
                }
            }
            Reset(lane);
        }
    }
    Stats Take() { return std::exchange(stats_, {}); }
private:
    struct Entry {
        Range range;
        uint64_t generation = 0, batch = 0;
        size_t lane = 0;
    };
    struct MatchResult { bool whole = false, all = true, any = false; uint64_t span_bytes = 0; };
    std::array<Entry, kEntries> entries_{};
    std::array<uint8_t, kEntries / kWays> next_{};
    struct CopiedRange { const Range* range; size_t lane; };
    std::array<CopiedRange, (kLanes - 1) * kRanges> copied_;
    uint64_t generation_ = 1, batch_ = 0;
    Stats stats_;
    // Only complete sampled draws' actual writes in this joined batch. Physical source intervals
    // ignore GPU layout, strides and destination resources: overlap alone cannot authorize reuse.
    void MeasureUnion(size_t count) {
        std::sort(copied_.begin(), copied_.begin() + count, [](const CopiedRange& a, const CopiedRange& b) {
            const Key& x = a.range->key;
            const Key& y = b.range->key;
            return x.parent < y.parent || (x.parent == y.parent && x.source < y.source);
        });
        stats_.copied_ranges += count;
        uint64_t parent = 0;
        uintptr_t covered = 0;
        std::array<uintptr_t, kLanes> lane_covered{};
        for (size_t i = 0; i < count; ++i) {
            const auto& item = copied_[i];
            const Key& key = item.range->key;
            if (key.parent != parent) {
                parent = key.parent;
                covered = 0;
                lane_covered.fill(0);
            }
            const uintptr_t end = key.source + uintptr_t(item.range->Bytes());  // checked by Add
            auto extend = [&](uintptr_t& previous) -> uint64_t {
                if (end <= previous) return 0;
                const auto bytes = end - std::max(key.source, previous);
                previous = end;
                return bytes;
            };
            stats_.union_bytes += extend(covered);
            stats_.lane_union_bytes += extend(lane_covered[item.lane]);
        }
    }
    static void Reset(Lane& lane) {
        lane.draw_count = lane.range_count = 0;
        lane.sampled = lane.skipped = lane.skipped_bytes = 0;
        lane.active = false;
    }
    static size_t Slot(const Key& key) {
        uint64_t h = key.parent ^ key.source;
        for (uint64_t value : {key.first, key.end, uint64_t(key.stride)}) h = (h ^ value) * 0x9E3779B97F4A7C15ull;
        return size_t(h ^ (h >> 32)) & (kEntries - kWays);
    }
    bool Matches(const Entry& entry, const Range& range, size_t owner, bool concurrent) const {
        return entry.generation == generation_ && entry.lane != owner && entry.range.key == range.key &&
            (concurrent ? entry.batch == batch_ : entry.batch < batch_);
    }
    MatchResult Match(const Lane& lane, const Draw& draw, size_t owner, bool concurrent) const {
        MatchResult result;
        std::array<uintptr_t, kWays> resources{};
        size_t candidates = 0;
        for (size_t i = 0; i < draw.count; ++i) {
            const Range& range = lane.ranges[draw.first + i];
            std::array<uintptr_t, kWays> found{};
            size_t count = 0;
            for (size_t way = 0, slot = Slot(range.key); way < kWays; ++way) {
                const Entry& entry = entries_[slot + way];
                if (Matches(entry, range, owner, concurrent)) found[count++] = entry.range.resource;
            }
            result.all &= count != 0;
            result.any |= count != 0;
            if (count && range.copied) result.span_bytes += range.Bytes();
            if (i == 0) { resources = found; candidates = count; }
            else {
                size_t retained = 0;
                for (size_t candidate = 0; candidate < candidates; ++candidate) {
                    bool keep = false;
                    for (size_t j = 0; j < count; ++j) keep |= resources[candidate] == found[j];
                    if (keep) resources[retained++] = resources[candidate];
                }
                candidates = retained;
            }
        }
        result.whole = draw.count && candidates;
        return result;
    }
    void Publish(const Range& range, size_t owner) {
        const size_t slot = Slot(range.key);
        size_t same = kWays, stale = kWays;
        for (size_t way = 0; way < kWays; ++way) {
            const Entry& entry = entries_[slot + way];
            if (entry.generation != generation_) { if (stale == kWays) stale = way; }
            else if (entry.range.key == range.key && entry.range.resource == range.resource) { same = way; break; }
        }
        uint8_t& next = next_[slot / kWays];
        const size_t way = same != kWays ? same : stale != kWays ? stale : next;
        if (same == kWays && stale == kWays) ++stats_.evictions;
        entries_[slot + way] = {range, generation_, batch_, owner};
        if (same == kWays) next = uint8_t((way + 1) % kWays);
    }
};
} // namespace gpu
