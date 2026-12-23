#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(_WIN32) && defined(__SSE4_1__) && defined(__x86_64__)
#include <smmintrin.h>
#endif

#include "gpu/state.h"

namespace gpu {

// The two raw 16-byte loads in this layout cover one 28-byte record.
struct SparseUploadProbe {
    static constexpr uint32_t kMaxIndices = 4096;
    static constexpr uint64_t kMaxBytes = 2u << 20;
    struct Result {
        bool valid = false;
        uint64_t marked_bytes = 0;
        uint32_t runs = 0;
        uint32_t unmarked_chunks = 0;
    };
    struct CopyResult {
        bool valid = false;
        uint64_t hole_bytes = 0, written_bytes = 0, skipped_bytes = 0;
        uint32_t compared_blocks = 0, write_runs = 0;
    };

    static bool Eligible(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max,
                         uint64_t first, uint64_t end, bool native_restart) {
        if (!native_restart || a.prim != kPrimTriangleStrip || a.fenced || !a.snapshot ||
            !a.indices || a.index32 || a.index_endian > 1 || !a.count || !a.streams ||
            !vs.straight_vertex_flow || vs.unknown || vs.memexport || vs.fetch_anywhere ||
            vs.fetches.size() != 2 || vs.fetches[0].anywhere || vs.fetches[1].anywhere) return false;
        const auto& p = a.streams[0];
        const auto& n = a.streams[1];
        return p.data && p.data == n.data && p.first == n.first && p.size == n.size &&
               p.endian == n.endian && p.endian <= 3 && p.fetch.stride == 28 && n.fetch.stride == 28 &&
               p.fetch.address == 0 && n.fetch.address == 12 &&
               (p.fetch.format & 63) == 57 && (n.fetch.format & 63) == 7 &&
               p.first <= first && end <= p.size && Bounds(a, min, max, first, end);
    }

    // After Eligible, the caller checks the actual bound resource and descriptor extent.
    // Count 256-byte buckets at their real placement, clipped to the original copy.
    static Result Measure(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first,
                          uint64_t end, uint64_t gpu_offset) {
        Coverage coverage;
        if (!coverage.Build(a, min, max, first, end, gpu_offset)) return {};
        return coverage.Count();
    }

    // Enumerate the same stratified, complete physical buckets used by CopyExactHoles.
    // The caller verifies Eligible and the descriptor bounds. No mapped bytes are read.
    template<class Visit>
    static Result VisitHoles(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first,
                             uint64_t end, uint64_t gpu_offset, uint32_t max_blocks, Visit&& visit) {
        Coverage coverage;
        if (!coverage.Build(a, min, max, first, end, gpu_offset)) return {};
        const auto result = coverage.Count();
        coverage.Visit(result.unmarked_chunks, max_blocks,
                       [&](uint32_t begin) { visit(gpu_offset + begin); });
        return result;
    }

    // Emit all conservative read runs, coalesced and clipped to the uploaded span.
    // Eligible's two DWORD-aligned 16-byte loads already include the final fetch halo.
    template<class Visit>
    static Result VisitMarked(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first,
                              uint64_t end, uint64_t gpu_offset, Visit&& visit) {
        Coverage coverage;
        if (!coverage.Build(a, min, max, first, end, gpu_offset)) return {};
        const uint64_t base = gpu_offset - coverage.offset;
        uint64_t pending_lo = 0, pending_hi = 0;
        for (uint32_t w = 0; w <= coverage.last / 64; ++w) {
            uint64_t marked = coverage.bits[w];
            while (marked) {
                const uint32_t first_bit = std::countr_zero(marked);
                const uint32_t n = std::countr_one(marked >> first_bit);
                const uint64_t lo = std::max(gpu_offset, base + (64 * w + first_bit) * kBucket);
                const uint64_t hi = std::min(gpu_offset + end - first, base + (64 * w + first_bit + n) * kBucket);
                if (pending_hi != lo) {
                    if (pending_hi > pending_lo) visit(pending_lo, pending_hi - pending_lo);
                    pending_lo = lo;
                }
                pending_hi = hi;
                if (first_bit + n == 64) break;
                marked &= UINT64_MAX << (first_bit + n);
            }
        }
        if (pending_hi > pending_lo) visit(pending_lo, pending_hi - pending_lo);
        return coverage.Count();
    }

    // Caller owns a fresh, CPU-readable ring allocation and immutable source. On failure
    // nothing was written. Even another shader reading outside this draw sees dense bytes.
    static CopyResult CopyExactHoles(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first,
                                     uint64_t end, uint64_t gpu_offset, uint8_t* destination,
                                     const uint8_t* source, uint32_t max_compare_blocks) {
        if (!destination || !source || !max_compare_blocks || end <= first) return {};
        const uint64_t bytes = end - first;
        const uintptr_t dst = uintptr_t(destination), src = uintptr_t(source);
        if (bytes > UINTPTR_MAX - dst || bytes > UINTPTR_MAX - src ||
            (dst > src ? dst - src : src - dst) < bytes) return {};
        Coverage coverage;
        if (!coverage.Build(a, min, max, first, end, gpu_offset)) return {};

        CopyResult result{true};
        uint32_t pending = 0;
        auto write_until = [&](uint32_t boundary) {
            if (boundary > pending) {
                std::memcpy(destination + pending, source + pending, boundary - pending);
                result.written_bytes += boundary - pending;
                ++result.write_runs;
            }
        };
        const uint32_t hole_count = coverage.Count().unmarked_chunks;
        result.hole_bytes = uint64_t(hole_count) * kBucket;
        coverage.Visit(hole_count, max_compare_blocks, [&](uint32_t begin) {
            ++result.compared_blocks;
            if (!EqualBlock(destination + begin, source + begin)) return;
            write_until(begin);
            pending = begin + kBucket;
            result.skipped_bytes += kBucket;
        });
        write_until(uint32_t(bytes));
        return result;
    }

private:
    static constexpr uint32_t kBucket = 256;
    static bool EqualBlock(uint8_t* destination, const uint8_t* source) {
#if defined(_WIN32) && defined(__SSE4_1__) && defined(__x86_64__)
        // Ordinary D3D12 upload mappings are write-combined on discrete GPUs.
        // Stream aligned reads from the mapping. Only the immutable source is ordinary cached memory.
        if ((uintptr_t(destination) & 15) == 0) {
            auto delta = [&](size_t i) {
                return _mm_xor_si128(_mm_stream_load_si128(reinterpret_cast<__m128i*>(destination + i)),
                                     _mm_loadu_si128(reinterpret_cast<const __m128i*>(source + i)));
            };
            __m128i diff = delta(0);
            if (!_mm_testz_si128(diff, diff)) return false;
            for (size_t i = 16; i < kBucket; i += 16) diff = _mm_or_si128(diff, delta(i));
            return _mm_testz_si128(diff, diff) != 0;
        }
#endif
        return std::memcmp(source, destination, sizeof(uint64_t)) == 0 &&
               std::memcmp(source + sizeof(uint64_t), destination + sizeof(uint64_t), kBucket - sizeof(uint64_t)) == 0;
    }

    struct Coverage {
        // An unaligned 2 MiB range can touch one additional bucket.
        std::array<uint64_t, (kMaxBytes / kBucket + 1 + 63) / 64> bits;
        uint32_t offset, last, limit;

        bool Build(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first, uint64_t end, uint64_t gpu_offset) {
            if (!a.snapshot || a.fenced || a.prim != kPrimTriangleStrip ||
                !a.indices || a.index32 || a.index_endian > 1 || !a.count || a.count > kMaxIndices ||
                !Bounds(a, min, max, first, end) || end - first > kMaxBytes || gpu_offset % 4 ||
                gpu_offset > UINT32_MAX || end - first > (uint64_t(1) << 32) - gpu_offset) return false;
            offset = uint32_t(gpu_offset % kBucket);
            limit = offset + uint32_t(end - first);
            last = (limit - 1) / kBucket;
            const uint32_t words = last / 64 + 1;
            std::memset(bits.data(), 0, words * sizeof(bits[0]));
            uint32_t observed_min = UINT32_MAX, observed_max = 0;
            for (uint32_t i = 0; i < a.count; ++i) {
                uint16_t value;
                std::memcpy(&value, a.indices + size_t(i) * 2, 2);
                if (a.index_endian == 1) value = uint16_t((value >> 8) | (value << 8));
                if (value == 0xffff) continue;
                if (value < min || value > max) return false;
                if (value < observed_min) observed_min = value;
                if (value > observed_max) observed_max = value;
                // The uploaded first vertex already includes base_vertex; DrawArgs.indices
                // points at index zero of this draw even when DrawArgs.start is nonzero.
                const uint32_t begin = offset + (value - min) * 28;
                const uint32_t b0 = begin / kBucket, b1 = (begin + 27) / kBucket;
                bits[b0 / 64] |= uint64_t(1) << (b0 % 64);
                bits[b1 / 64] |= uint64_t(1) << (b1 % 64);
            }
            return observed_min == min && observed_max == max;
        }
        Result Count() const {
            const uint32_t words = last / 64 + 1;
            Result result{true};
            result.unmarked_chunks = last + 1;
            uint64_t preceding = 0;
            for (uint32_t i = 0; i < words; ++i) {
                const uint64_t word = bits[i];
                const uint32_t marked = std::popcount(word);
                result.unmarked_chunks -= marked;
                result.marked_bytes += uint64_t(marked) * kBucket;
                result.runs += std::popcount(word & ~((word << 1) | preceding));
                preceding = word >> 63;
            }
            // The verified extrema necessarily mark both bounding buckets.
            result.marked_bytes -= offset + (last + 1) * kBucket - limit;
            return result;
        }

        template<class VisitBlock>
        void Visit(uint32_t holes_total, uint32_t budget, VisitBlock&& visit) const {
            const uint32_t samples = holes_total < budget ? holes_total : budget;
            if (!samples) return;
            uint32_t rank = 0, emitted = 0, next = holes_total / (2 * samples);
            for (uint32_t i = 0; i <= last / 64 && emitted < samples; ++i) {
                uint64_t holes = ~bits[i];
                if (i == last / 64) holes &= UINT64_MAX >> (63 - last % 64);
                const uint32_t count = std::popcount(holes);
                if (next >= rank + count) { rank += count; continue; }
                while (holes && emitted < samples) {
                    const uint32_t block = i * 64 + std::countr_zero(holes);
                    holes &= holes - 1;
                    if (rank++ != next) continue;
                    visit(block * kBucket - offset);
                    ++emitted;
                    next = ((2 * emitted + 1) * holes_total) / (2 * samples);
                }
            }
        }
    };
    static bool Bounds(const DrawArgs& a, uint32_t min, uint32_t max, uint64_t first, uint64_t end) {
        const int64_t low = int64_t(min) + a.base_vertex, high = int64_t(max) + a.base_vertex;
        return min <= max && max < 0xffff && low >= 0 && high < (1 << 23) &&
               first == uint64_t(low) * 28 && end == (uint64_t(high) + 1) * 28;
    }
};
}
