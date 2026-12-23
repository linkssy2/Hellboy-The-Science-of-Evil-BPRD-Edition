#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>
#include <span>
#include <vector>

#include "gpu/state.h"
#include "gpu/draw_payload.h"
#include "gpu/capture_arena.h"
#include "gpu/capture_span_cache.h"
#include "gpu/draw_snapshot_diag.h"
#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
#include <intrin.h>
#endif

namespace gpu {

// a 32 bit index in host order; the swaps of xenos::SwapEndian, inline
inline uint32_t SwapIndex32(uint32_t v, uint32_t e) {
    switch (e) {
        case 1: return (v & 0xFF00FF00u) >> 8 | (v & 0x00FF00FFu) << 8;
        case 2: return __builtin_bswap32(v);
        case 3: return v >> 16 | v << 16;
        default: return v;
    }
}

// Copy the original guest bytes when a private destination is available. Only the range uses host-endian indices.
template<bool Copy>
#ifdef __clang__
[[clang::always_inline]]
#endif
inline bool ScanRange16(const DrawArgs& a, int64_t& low, int64_t& high, uint8_t* __restrict out) {
    uint16_t lo = 0xFFFF, end = 0;
    const bool swap = a.index_endian == 1;
    const uint8_t* __restrict indices = a.indices;
    for (size_t i = 0; i < a.count; ++i) {
        uint16_t v;
        std::memcpy(&v, indices + i * 2, 2);
        if constexpr (Copy) std::memcpy(out + i * 2, &v, 2);
        v = swap ? __builtin_bswap16(v) : v;
        lo = std::min(lo, v);
        // Incrementing in 16 bits maps the strip cut to zero, below every valid exclusive end.
        end = std::max(end, uint16_t(v + 1));
    }
    low = int64_t(lo) + a.base_vertex;
    high = int64_t(end ? end : 1) + a.base_vertex;
    return end != 0;
}

#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
template<bool Copy>
__attribute__((target("avx512f,avx512bw")))
inline bool WideRange16(const DrawArgs& a, int64_t& low, int64_t& high, uint8_t* out) {
    if constexpr (!Copy) return ScanRange16<false>(a, low, high, out);
    // Keep the bounds and the copy on the same loads. A restrict-qualified
    // output lets Clang split off a memcpy and read the guest indices twice.
    using Words = uint16_t __attribute__((vector_size(64)));
    Words first[2] = {~Words{}, ~Words{}}, end[2]{};
    const size_t count = a.count;
    const bool swap = a.index_endian == 1;
    size_t i = 0;
    for (; i + 64 <= count; i += 64) {
#pragma unroll
        for (unsigned j = 0; j < 2; ++j) {
            const auto offset = 2 * i + j * sizeof(Words);
            Words v;
            std::memcpy(&v, a.indices + offset, sizeof(v));
            std::memcpy(out + offset, &v, sizeof(v));
            if (swap) v = (v << 8) | (v >> 8);
            first[j] = __builtin_elementwise_min(first[j], v);
            end[j] = __builtin_elementwise_max(end[j], v + 1);
        }
    }
    Words lo = __builtin_elementwise_min(first[0], first[1]);
    Words hi = __builtin_elementwise_max(end[0], end[1]);
    // Inactive lanes act as strip cuts. Never read or write past the last index.
    for (; i < count; i += 32) {
        const __mmask32 mask = UINT32_MAX >> (32 - std::min<size_t>(count - i, 32));
        const auto raw = _mm512_mask_loadu_epi16(_mm512_set1_epi16(-1), mask, a.indices + 2 * i);
        _mm512_mask_storeu_epi16(out + 2 * i, mask, raw);
        Words v = (Words)raw;
        if (swap) v = (v << 8) | (v >> 8);
        lo = __builtin_elementwise_min(lo, v);
        hi = __builtin_elementwise_max(hi, v + 1);
    }
    const uint16_t limit = __builtin_reduce_max(hi);
    low = int64_t(__builtin_reduce_min(lo)) + a.base_vertex;
    high = int64_t(limit ? limit : 1) + a.base_vertex;
    return limit != 0;
}

inline bool WideIndexScan() {
    static const bool supported = [] {
        // Windows checks OS support for AVX-512F. The 16-bit operations also need AVX-512BW.
        if (!IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE)) return false;
        int r[4];
        __cpuidex(r, 7, 0);
        return (r[1] & (1u << 30)) != 0;
    }();
    return supported;
}
#endif

template<bool Copy>
inline bool VertexRange16(const DrawArgs& a, int64_t& low, int64_t& high, uint8_t* __restrict out) {
#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
    if (a.count >= 256 && WideIndexScan()) return WideRange16<Copy>(a, low, high, out);
#endif
    return ScanRange16<Copy>(a, low, high, out);
}

// the vertices a draw reads, strip cuts left out; false for none
inline bool VertexRange(const DrawArgs& a, int64_t& low, int64_t& high) {
    if (!a.indices) {
        low = a.start;
        high = int64_t(a.start) + a.count;
        return a.count != 0;
    }
    if (!a.index32) return VertexRange16<false>(a, low, high, nullptr);
    uint32_t min = UINT32_MAX;
    uint32_t max = 0;
    auto take = [&](uint32_t v) {
        if (v == 0xFFFF || v == 0xFFFFFFFF) return;
        min = std::min(min, v);
        max = std::max(max, v);
    };
    uint32_t e = a.index_endian;
    for (uint32_t i = 0; i < a.count; i++) {
        uint32_t v;
        std::memcpy(&v, a.indices + size_t(i) * 4, 4);
        take(SwapIndex32(v, e));
    }
    low = int64_t(min) + a.base_vertex;
    high = int64_t(max) + a.base_vertex + 1;
    return min <= max;
}

// A cold city strip needs the same private index bytes as a warm one.
// A valid vertex rules out empty captures before we reserve that storage.
inline bool ColdCityStrip(const DrawArgs& a, const ShaderInfo* info, const CaptureArena& arena,
                          const CaptureSpanCache& spans, size_t streams) {
    const auto& s = a.streams[0];
    if (a.prim != kPrimTriangleStrip || a.count < 3 || a.count > UINT32_MAX / 4 || !s.data || s.fetch.stride != 28 ||
        s.size <= s.first || s.size - s.first < CaptureSpanCache::kContainmentMinimum ||
        !info || info->unknown || info->memexport || !info->straight_vertex_flow || info->fetch_anywhere ||
        streams > 32 || info->fetches.size() != streams || !spans.StaticMeshesActive() ||
        !arena.Source() || !arena.Source()->allow_static) return false;
    for (size_t i = 0; i < a.count; ++i) {
        uint16_t v;
        std::memcpy(&v, a.indices + 2 * i, 2);
        if (v == 0xffff) continue;
        const int64_t vertex = int64_t(a.index_endian == 1 ? __builtin_bswap16(v) : v) + a.base_vertex;
        return vertex * 28 >= s.first && (vertex + 1) * 28 <= s.size;
    }
    return false;
}

// The bytes of each stream the draw reads, once per stream and stride.
// linear is the unused tail of separate parent storage, kept alive through replay.
template <class Captured>
void CopyDraw(const DrawArgs& a, size_t stream_count, bool whole, Captured& c, const ShaderInfo* info = nullptr,
              DrawCopyDiagnostics* diagnostics = nullptr, CaptureArena* arena = nullptr,
              CaptureSpanCache* span_cache = nullptr, bool* segmented = nullptr, bool slice_fallback = true,
              PayloadBlocks* blocks = nullptr, std::span<uint8_t>* linear = nullptr) {
    if (segmented) *segmented = false;
    c.draw = a;
    c.draw.snapshot = 0;  // the queue assigns a fresh identity after copying, including recycled Command storage
    c.draw.vertex_parent = 0;
    c.draw.shared_indices = false;
    c.draw.index_min16 = 0xFFFF;
    c.draw.index_max16 = 0;
    if (a.streams) c.streams.assign(a.streams, a.streams + stream_count);
    else c.streams.clear();
    c.draw.streams = c.streams.empty() ? nullptr : c.streams.data();
    size_t index_bytes = a.indices ? size_t(a.count) * (a.index32 ? 4 : 2) : 0;
    if (diagnostics) diagnostics->Begin(a.fenced, index_bytes);
    // read as the draw runs, before the render thread signals a fence past it
    if (a.fenced) return;
    int64_t low = 0;
    int64_t high = UINT32_MAX;
    // Only complete translated metadata may narrow the shader-wide fallback.
    bool classified = whole && info && !info->unknown && info->fetch_anywhere &&
                      info->fetches.size() == c.streams.size() &&
                      std::any_of(info->fetches.begin(), info->fetches.end(), [](const auto& f) { return f.anywhere; });
    auto reads_whole = [&](const StreamFetch& sf) {
        if (!classified) return whole;
        // Match the renderer: a computed fetch protects every alias of its
        // original data pointer, including attributes with another stride.
        for (size_t i = 0; i < c.streams.size(); ++i)
            if (info->fetches[i].anywhere && c.streams[i].data == sf.data) return true;
        return false;
    };
    bool bounded = !whole || std::any_of(c.streams.begin(), c.streams.end(),
                                       [&](const auto& sf) { return sf.data && !reads_whole(sf); });
    const bool can_segment = span_cache && segmented && a.count && !diagnostics && span_cache->ActiveFor(arena) &&
                             !c.streams.empty() && c.streams.size() <= CaptureSpanCache::kMaxStreams;
    // The common interleaved layout has one buffer and several attributes.
    // Validate the actual source views, including their individual byte bounds.
    const bool interleaved = can_segment && !whole &&
        std::all_of(a.streams + 1, a.streams + stream_count, [&](const StreamFetch& sf) {
            const auto& first = a.streams[0];
            return sf.data == first.data && sf.fetch.stride == first.fetch.stride &&
                   sf.first == first.first && sf.size == first.size;
        });
    const bool grow = index_bytes > c.data.capacity();
    const bool fits = linear && interleaved && !a.index32 && index_bytes && index_bytes <= linear->size();
    // An active slice can hide a retained allocation that is itself the source.
    // Finish holding the streams before detaching or growing that allocation.
    bool indices_ready = can_segment && bounded && a.indices && !a.index32 &&
        (fits || !grow || (interleaved && !c.data.IsSlice() && ColdCityStrip(a, info, *arena, *span_cache, stream_count)));
    if (indices_ready) {
        const uintptr_t out = uintptr_t(fits ? linear->data() : c.data.data());
        auto overlaps = [&](const uint8_t* source, size_t bytes, size_t dest_bytes) {
            const uintptr_t at = uintptr_t(source);
            return source && bytes && (at < out ? out - at < bytes : at - out < dest_bytes);
        };
        // The stream cache still needs its source bytes. A caller may be recapturing a prior private payload.
        indices_ready = !overlaps(a.indices, index_bytes, fits ? index_bytes : c.data.capacity()) &&
            std::none_of(a.streams, a.streams + (interleaved ? 1 : stream_count), [&](const StreamFetch& sf) {
                return sf.size > sf.first && overlaps(sf.data, sf.size - sf.first, index_bytes);
            });
        if (indices_ready && grow && !fits) {
            // All interleaved aliases have the same source range. Growing now can no longer invalidate it.
            try { c.data.EnsureForOverwrite(index_bytes, blocks); }
            catch (const std::bad_alloc&) { indices_ready = false; }
        }
    }
    CaptureSpanCache::IndexSpan* slot = nullptr;
    StaticIndexStorage::Entry* city = nullptr;
    if (indices_ready && interleaved && slice_fallback && a.prim == kPrimTriangleStrip) {
        const auto stride = a.streams[0].fetch.stride;
        if ((stride == 28 || stride == 36) && a.count >= 256 && a.count <= 16384)
            slot = city = span_cache->CityIndices(a.indices, uint32_t(index_bytes), a.index_endian);
        else if (stride == 24 && span_cache->TryIndices() && a.count >= 1024 && a.count <= 8192 &&
                 arena->Source() && arena->Source()->allow_static && arena->Source()->full_static_pool &&
                 SkinnedStrip24(a, stream_count))
            slot = span_cache->FindIndices(a.indices, uint32_t(index_bytes), a.index_endian);
    }
    const bool index_hit = slot && slot->owned;
    const bool use_linear = fits && indices_ready && !index_hit;
    auto* output = use_linear ? linear->data() : c.data.data();
    bool any;
    if (index_hit) {
        low = int64_t(slot->lo) + a.base_vertex;
        high = int64_t(slot->hi) + a.base_vertex + 1;
        any = true;
    } else {
        any = !bounded || (indices_ready ? VertexRange16<true>(a, low, high, output) : VertexRange(a, low, high));
        if (slot && any) {
            const auto lo = uint16_t(low - a.base_vertex), hi = uint16_t(high - a.base_vertex - 1);
            if (city) span_cache->SaveCityIndices(*city, output, lo, hi);
            else span_cache->SaveIndices(*slot, a.indices, uint32_t(index_bytes), a.index_endian, output, lo, hi);
        }
    }
    auto range = [&](const StreamFetch& sf, bool all) -> CaptureSpanCache::Key {
        const uint32_t stride = std::max(sf.fetch.stride, 4u);
        uint64_t first = std::max<uint64_t>(uint64_t(all ? 0 : std::max<int64_t>(low, 0)) * stride, sf.first);
        uint64_t end = std::min<uint64_t>(uint64_t(all ? UINT32_MAX : std::max<int64_t>(high, 0)) * stride, sf.size);
        if (!sf.data || (!all && !any) || end <= first) first = end = sf.first;
        return {sf.data, stride, uint32_t(first), uint32_t(end)};
    };
    auto capture_indices = [&] {
        if (index_hit) {
            c.data.SetSlice(std::span(slot->owned, index_bytes));
            c.draw.shared_indices = true;
        } else if (use_linear) {
            // Only commit after Hold succeeds. Each draw owns its own index range.
            c.data.SetSlice(linear->first(index_bytes));
            *linear = linear->subspan(index_bytes);
        } else c.data.EnsureForOverwrite(index_bytes, blocks);
        if (index_bytes) {
            if (!indices_ready) std::memcpy(c.data.data(), a.indices, index_bytes);
            c.draw.indices = c.data.data();
            // Only the fused path inspected exactly these immutable bytes. A second read could differ.
            if (indices_ready && any) {
                c.draw.index_min16 = uint16_t(low - a.base_vertex);
                c.draw.index_max16 = uint16_t(high - a.base_vertex - 1);
            }
        }
    };
    if (interleaved) {
        const auto& sf = c.streams.front();
        const auto key = range(sf, false);
        if (key.end > key.first && key.end - sf.first <= UINTPTR_MAX - uintptr_t(sf.data)) {
            try {
                const size_t bytes = key.end - key.first;
                const auto held = span_cache->Hold(key, sf.data + (key.first - sf.first), bytes);
                if (held.data) {
                    capture_indices();
                    for (auto& attr : c.streams) {
                        attr.data = held.data;
                        attr.first = key.first;
                        attr.size = key.end;
                    }
                    *segmented = true;
                    span_cache->Commit(held.reused ? bytes : 0);
                    return;
                }
            } catch (const std::bad_alloc&) {
                // Keep the original stream descriptors for the complete fallback.
            }
        }
    }

    // a draw has a few streams: a linear search, in memory kept from draw to draw
    struct Span {
        const uint8_t* data;
        uint32_t stride;
        uint32_t first, end;
        size_t at;
        bool copied = false;
        const uint8_t* held = nullptr;
    };
    static thread_local std::vector<Span> spans;
    spans.clear();
    auto find = [&](const StreamFetch& sf) {
        uint32_t stride = std::max(sf.fetch.stride, 4u);
        auto same = [&](const Span& p) { return p.data == sf.data && p.stride == stride; };
        return std::find_if(spans.begin(), spans.end(), same);
    };
    size_t total = index_bytes;
    for (const StreamFetch& sf : c.streams) {
        if (find(sf) != spans.end()) continue;
        const auto key = range(sf, reads_whole(sf));
        spans.emplace_back() = {sf.data, key.stride, key.first, key.end, total};
        total += key.end - key.first;
    }

    // Opt-in parent-owned spans. Keep the original plan and pointer-alias classes;
    // an empty span's placeholder pointer can affect renderer alias propagation.
    if (can_segment && !interleaved) {
        bool supported = true;
        for (const auto& sf : c.streams) {
            const Span& span = *find(sf);
            const size_t shift = span.first >= sf.first ? span.first - sf.first : SIZE_MAX;
            supported &= sf.data && span.end > span.first && span.first >= sf.first && span.end <= sf.size &&
                         shift <= UINTPTR_MAX - uintptr_t(sf.data) &&
                         span.end - span.first <= UINTPTR_MAX - (uintptr_t(sf.data) + shift);
        }
        if (supported) {
            try {
                uint64_t reused = 0;
                for (const auto& sf : c.streams) {
                    Span& span = *find(sf);
                    if (span.held) continue;
                    const size_t bytes = span.end - span.first;
                    const auto result = span_cache->Hold({span.data, span.stride, span.first, span.end},
                                                       sf.data + (span.first - sf.first), bytes);
                    if (!result.data) { supported = false; break; }
                    span.held = result.data;
                    if (result.reused) reused += bytes;
                }
                if (supported) {
                    // No stream metadata changes before all optional allocations
                    // succeed, so failure can still use the complete original tail.
                    capture_indices();
                    for (auto& sf : c.streams) {
                        const Span& span = *find(sf);
                        sf.data = span.held;
                        sf.first = span.first;
                        sf.size = span.end;
                    }
                    *segmented = true;
                    span_cache->Commit(reused);
                    return;
                }
            } catch (const std::bad_alloc&) {
                // Existing parent bytes stay owned; optional reuse cannot make
                // allocation failure bypass the original complete capture path.
            }
        }
    }

    // Retain the high-water extent on shorter draws. Every byte in [0,total) is overwritten below;
    // growth therefore needs neither initialization nor preservation of an earlier capture.
    bool sliced = false;
    if (slice_fallback && arena && total) {
        try {
            auto slice = arena->Append(total);
            c.data.SetSlice(slice);
            sliced = true;
            indices_ready = false;
        } catch (const std::bad_alloc&) {
            // Optional allocation strategy only. Earlier parent slices remain
            // valid; use the original owned capture when an append fails.
        }
    }
    if (!sliced && (c.data.IsSlice() || c.data.size() < total)) {
        const size_t old_size = c.data.size(), old_capacity = c.data.capacity();
        if (total > old_capacity) indices_ready = false;
        c.data.EnsureForOverwrite(total, blocks);
        if (diagnostics) diagnostics->Grew(old_size, old_capacity, total);
    }
    if (index_bytes) {
        // If holding the vertex span failed, preserve the exact bytes used to derive the bounds.
        if (index_hit) std::memcpy(c.data.data(), slot->owned, index_bytes);
        else if (use_linear) std::memcpy(c.data.data(), output, index_bytes);
        else if (!indices_ready) std::memcpy(c.data.data(), a.indices, index_bytes);
        c.draw.indices = c.data.data();
    }
    for (StreamFetch& sf : c.streams) {
        Span& span = *find(sf);
        uint8_t* to = c.data.data();
        if (span.at) to += span.at;  // an entirely empty capture may have no allocation
        // Several shader attributes may fetch the same captured stream.
        if (!span.copied) {
            const size_t bytes = span.end - span.first;
            const uint8_t* from = bytes ? sf.data + (span.first - sf.first) : nullptr;
            if (bytes) std::memcpy(to, from, bytes);
            if (diagnostics) {
                const size_t original = whole && sf.data && sf.size > sf.first ? sf.size - sf.first : bytes;
                diagnostics->Stream(from, to, bytes, original - bytes);
            }
        }
        span.copied = true;
        sf.data = to;
        sf.first = span.first;
        sf.size = span.end;
    }
    if (span_cache) span_cache->Fallback(total - index_bytes);
}

}  // namespace gpu
