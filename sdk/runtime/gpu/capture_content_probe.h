#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

#include "gpu/state.h"

namespace gpu {

// Evidence only. References belong to successfully appended children of the one
// pending producer-owned TileReplay. End/Abort invalidates them before publication
// or destruction. No saved pointer or hash ever supplies a draw's bytes.
class CaptureContentProbe {
public:
    static constexpr size_t kEntries = 8192, kWays = 4, kMaxStreams = 256;
    static constexpr uint64_t kParentCadence = 64, kMaxWork = 256ull << 20;
    struct Counts {
        uint64_t eligible = 0, eligible_bytes = 0, candidates = 0, layout_misses = 0;
        uint64_t comparisons = 0, compared_bytes = 0, matches = 0, matched_bytes = 0, differences = 0;
        uint64_t same_draw_matches = 0, same_draw_bytes = 0;
        uint64_t misses = 0, evictions = 0, budget_skips = 0, budget_bytes = 0;
    };
    struct Totals {
        uint64_t parents = 0, sampled_parents = 0, closed = 0, sampled_closed = 0, capped_parents = 0;
        uint64_t aborted = 0, sampled_aborted = 0;
        uint64_t sampled_draws = 0, unsampled_draws = 0, borrowed = 0, empty = 0, invalid = 0;
        uint64_t work_bytes = 0;
        Counts spans, bundles;  // alternatives: never add their matched bytes as savings
    } totals;

    explicit CaptureContentProbe(uint64_t work_limit = kMaxWork) noexcept
        : work_limit_(work_limit < kMaxWork ? work_limit : kMaxWork) {}
    void Begin() noexcept {
        Abort();
        active_ = true;
        sampled_ = parent_sequence_++ % kParentCadence == 0;
        ++totals.parents;
        totals.sampled_parents += sampled_;
        work_ = 0;
        capped_ = false;
        if (++generation_ == 0) {
            for (auto& e : spans_) e.generation = 0;
            for (auto& e : bundles_) e.generation = 0;
            generation_ = 1;
        }
    }
    void End() noexcept {
        if (active_) {
            ++totals.closed;
            totals.sampled_closed += sampled_;
            totals.capped_parents += sampled_ && capped_;
        }
        active_ = sampled_ = false;
    }
    void Abort() noexcept {
        if (active_) { ++totals.aborted; totals.sampled_aborted += sampled_; }
        active_ = sampled_ = false;
    }
    bool Sampled() const noexcept { return active_ && sampled_; }
    void UnsampledDraw() noexcept { if (active_ && !sampled_) ++totals.unsampled_draws; }
    void ResetWindow() noexcept { totals = {}; }  // cadence/work/ownership do not reset at a log boundary

    // The current owned copy is the captured value of mutable source memory.
    // Comparing owned-to-owned needs no additional read of guest memory.
    void Observe(const DrawArgs& original, const DrawArgs& captured, size_t streams,
                 const uint8_t* payload, size_t bytes) noexcept {
        if (!Sampled()) return;
        ++totals.sampled_draws;
        ++observation_;
        if (captured.fenced) { ++totals.borrowed; return; }
        if (!bytes) { ++totals.empty; return; }
        if (!Valid(original, captured, streams, payload, bytes)) { ++totals.invalid; return; }
        uint64_t source_key = Mix(uintptr_t(original.indices) ^ uint64_t(bytes));
        for (size_t i = 0; i < streams; ++i) {
            const StreamFetch& sf = captured.streams[i];
            const size_t length = sf.size - sf.first;
            const uintptr_t source = uintptr_t(original.streams[i].data) + sf.first - original.streams[i].first;
            source_key = Mix(source_key ^ Mix(source) ^ Mix(length));
            bool duplicate = false;
            for (size_t j = 0; j < i; ++j)
                duplicate |= captured.streams[j].data == sf.data &&
                             captured.streams[j].size - captured.streams[j].first == length;
            if (length && !duplicate) Span(source, sf.data, length);
        }
        Bundle(source_key, captured, streams, payload, bytes);
    }

private:
    static uint64_t Mix(uint64_t value) noexcept {
        value ^= value >> 30; value *= 0xBF58476D1CE4E5B9ull;
        value ^= value >> 27; value *= 0x94D049BB133111EBull;
        return value ^ (value >> 31);
    }
    static size_t Bucket(uint64_t key) noexcept { return size_t(Mix(key)) & (kEntries - kWays); }
    static bool Inside(const uint8_t* p, size_t size, const uint8_t* base, size_t bytes) noexcept {
        const uintptr_t at = uintptr_t(p), begin = uintptr_t(base);
        return at >= begin && at - begin <= bytes && size <= bytes - (at - begin);
    }
    static bool Valid(const DrawArgs& original, const DrawArgs& captured, size_t streams,
                      const uint8_t* payload, size_t bytes) noexcept {
        if (!payload || bytes > size_t(std::numeric_limits<ptrdiff_t>::max()) || streams > kMaxStreams ||
            (streams && (!original.streams || !captured.streams))) return false;
        if (captured.indices && !Inside(captured.indices, size_t(captured.count) * (captured.index32 ? 4 : 2), payload, bytes))
            return false;
        for (size_t i = 0; i < streams; ++i) {
            const auto& sf = captured.streams[i];
            const auto& from = original.streams[i];
            if (sf.size < sf.first || sf.first < from.first || sf.size > from.size ||
                !Inside(sf.data, sf.size - sf.first, payload, bytes)) return false;
            const size_t offset = sf.first - from.first;
            if (sf.size != sf.first && (!from.data || uintptr_t(from.data) > UINTPTR_MAX - offset)) return false;
        }
        return true;
    }
    bool Compare(const uint8_t* a, const uint8_t* b, size_t bytes, Counts& counts) noexcept {
        // Charge reads of BOTH operands. No wrap and no hidden replacement copies.
        if (bytes > (work_limit_ - work_) / 2) {
            capped_ = true;
            ++counts.budget_skips; counts.budget_bytes += bytes;
            return false;
        }
        work_ += 2 * bytes; totals.work_bytes += 2 * bytes;
        ++counts.comparisons; counts.compared_bytes += bytes;
        if (std::memcmp(a, b, bytes) == 0) {
            ++counts.matches; counts.matched_bytes += bytes;
        } else ++counts.differences;
        return true;
    }
    struct SpanEntry {
        uint64_t generation = 0, observation = 0;
        uintptr_t source = 0;
        const uint8_t* owned = nullptr;
        size_t bytes = 0;
    };
    void Span(uintptr_t source, const uint8_t* owned, size_t bytes) noexcept {
        Counts& counts = totals.spans;
        ++counts.eligible; counts.eligible_bytes += bytes;
        const size_t first = Bucket(source ^ Mix(bytes));
        size_t same = kWays, vacant = kWays;
        for (size_t way = 0; way < kWays; ++way) {
            const auto& e = spans_[first + way];
            if (e.generation != generation_) { if (vacant == kWays) vacant = way; }
            else if (e.source == source && e.bytes == bytes) { same = way; break; }
        }
        if (same != kWays) {
            ++counts.candidates;
            const auto matches = counts.matches;
            Compare(spans_[first + same].owned, owned, bytes, counts);
            if (counts.matches != matches && spans_[first + same].observation == observation_) {
                ++counts.same_draw_matches; counts.same_draw_bytes += bytes;
            }
        } else { ++counts.misses; counts.evictions += vacant == kWays; }
        uint8_t& next = span_next_[first / kWays];
        const size_t way = same != kWays ? same : vacant != kWays ? vacant : next;
        spans_[first + way] = {generation_, observation_, source, owned, bytes};
        if (same == kWays) next = uint8_t((way + 1) % kWays);
    }
    struct BundleEntry {
        uint64_t generation = 0, source_key = 0;
        const DrawArgs* draw = nullptr;
        const uint8_t* payload = nullptr;
        size_t bytes = 0, streams = 0;
    };
    static bool SameLayout(const BundleEntry& prior, const DrawArgs& draw, size_t streams,
                           const uint8_t* payload) noexcept {
        const DrawArgs& old = *prior.draw;
        if (prior.streams != streams || old.prim != draw.prim || old.count != draw.count ||
            old.start != draw.start || old.index32 != draw.index32 || old.index_endian != draw.index_endian ||
            old.base_vertex != draw.base_vertex || bool(old.indices) != bool(draw.indices)) return false;
        if (draw.indices && uintptr_t(old.indices) - uintptr_t(prior.payload) != uintptr_t(draw.indices) - uintptr_t(payload))
            return false;
        for (size_t i = 0; i < streams; ++i) {
            const auto& a = old.streams[i]; const auto& b = draw.streams[i];
            if (a.first != b.first || a.size != b.size || a.endian != b.endian ||
                a.fetch.address != b.fetch.address || a.fetch.stride != b.fetch.stride ||
                a.fetch.format != b.fetch.format || a.fetch.swizzle != b.fetch.swizzle ||
                uintptr_t(a.data) - uintptr_t(prior.payload) != uintptr_t(b.data) - uintptr_t(payload)) return false;
        }
        return true;
    }
    void Bundle(uint64_t key, const DrawArgs& draw, size_t streams, const uint8_t* payload, size_t bytes) noexcept {
        Counts& counts = totals.bundles;
        ++counts.eligible; counts.eligible_bytes += bytes;
        const size_t first = Bucket(key);
        size_t same = kWays, vacant = kWays;
        for (size_t way = 0; way < kWays; ++way) {
            const auto& e = bundles_[first + way];
            if (e.generation != generation_) { if (vacant == kWays) vacant = way; }
            else if (e.source_key == key && e.bytes == bytes) { same = way; break; }
        }
        if (same != kWays) {
            ++counts.candidates;
            const auto& prior = bundles_[first + same];
            if (SameLayout(prior, draw, streams, payload)) Compare(prior.payload, payload, bytes, counts);
            else ++counts.layout_misses;
        } else { ++counts.misses; counts.evictions += vacant == kWays; }
        uint8_t& next = bundle_next_[first / kWays];
        const size_t way = same != kWays ? same : vacant != kWays ? vacant : next;
        bundles_[first + way] = {generation_, key, &draw, payload, bytes, streams};
        if (same == kWays) next = uint8_t((way + 1) % kWays);
    }
    std::array<SpanEntry, kEntries> spans_{};
    std::array<BundleEntry, kEntries> bundles_{};
    std::array<uint8_t, kEntries / kWays> span_next_{}, bundle_next_{};
    uint64_t generation_ = 0, parent_sequence_ = 0, work_ = 0, work_limit_, observation_ = 0;
    bool active_ = false, sampled_ = false, capped_ = false;
};

}  // namespace gpu
