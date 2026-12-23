#pragma once
#include <array>
#include <atomic>
#include <bit>
#include "gpu/capture_arena.h"
#include "gpu/capture_span_cache.h"
#include "gpu/contained_upload.h"

namespace gpu {

// Created before the producer starts. Blocks never move or change device identity.
// Only the producer acquires blocks. Workers pin while the parent owns a reference,
// so a pool-only reference cannot race a new reader of the old contents.
class MappedCaptures final : public CaptureSource {
public:
    static constexpr size_t kCapacity = 16;
    static_assert(StaticMeshStorage::kMaxBlocks <= kCapacity / 2);
    struct Block : CaptureMapping { void* resource = nullptr; };
    using Pins = std::array<std::shared_ptr<Block>, kCapacity>;
    bool Add(std::shared_ptr<Block> block) {
        if (!block || !block->resource || !block->data || count_ >= blocks_.size() ||
            !block->capacity || block->capacity > UINT32_MAX || block->capacity % 4) return false;
        const auto start = uintptr_t(block->data);
        const auto extent = start % kRegion + uint64_t(block->capacity);
        for (uint64_t i = 0; i * kRegion < extent; ++i)
            candidates_[(start / kRegion + i) % candidates_.size()] |= uint16_t(1u << count_);
        blocks_[count_++] = std::move(block);
        full_static_pool = count_ == kCapacity;
        return true;
    }
    size_t Count() const { return count_; }
    // The producer publishes only immutable records. The render owner swaps
    // slots between joined batches. No lane ever reads the producer hash table.
    bool EnableShadowViews() noexcept {
        if (!views_) views_.reset(new (std::nothrow) Views);
        return bool(views_);
    }
    void PublishMeshes(bool enabled) noexcept override {
        if (!views_ || views_->ready.load(std::memory_order_acquire)) return;
        auto& table = views_->tables[views_->writing];
        table.entries.fill({});
        if (enabled && meshes && !ShadowFailed()) {
            for (const auto& e : meshes->entries) {
                if (!e.serial || e.stride != 28 || e.bytes < 128 * 1024 || e.until_audit == 0xff) continue;
                const size_t i = meshes->Slot(e.serial);
                const auto& b = meshes->blocks[i];
                if (b.serial != e.serial || !b.mapping || !b.mapping->Fits(uintptr_t(e.owned) - uintptr_t(b.mapping->data), e.bytes))
                    continue;
                auto& row = table.entries[ShadowBucket(e.source, e.bytes)];
                for (auto& entry : row) if (!entry.source) {
                    if (!table.blocks[i]) table.blocks[i] = b.mapping;
                    entry = {e.source, e.owned, e.epoch, uint32_t(e.bytes), uint32_t(i)};
                    break;
                }
            }
        }
        views_->ready.store(true, std::memory_order_release);
    }
    void BeginShadowFrame() noexcept {
        if (!views_ || !views_->ready.load(std::memory_order_acquire)) return;
        views_->writing ^= 1;
        views_->tables[views_->writing].blocks = {};
        views_->ready.store(false, std::memory_order_release);
    }
    bool ShadowFailed() const noexcept { return proof_failed.load(std::memory_order_relaxed); }
    struct ShadowStats {
        uint64_t requested = 0, direct = 0, written = 0, hits = 0, audited = 0;
        uint32_t sample = 0;
    };
    const Block* PinShadow(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max,
                           Pins& pins, uint32_t& origin, ShadowStats& stats, bool enabled,
                           decltype(CaptureWriteWatch::unchanged) unchanged) const noexcept {
        if (!views_ || !a.fenced || a.snapshot || a.vertex_parent || !a.indices || !a.count || a.index32 ||
            a.prim != kPrimTriangleStrip || !a.streams || min > max || max >= 0xffff ||
            vs.unknown || vs.memexport || !vs.straight_vertex_flow || vs.fetch_anywhere || vs.fetches.size() != 1)
            return nullptr;
        const auto& s = a.streams[0];
        if (!s.data || s.fetch.stride != 28 || s.fetch.address || s.fetch.format != 0xf9 || s.endian != 2) return nullptr;
        const int64_t low = int64_t(min) + a.base_vertex, high = int64_t(max) + a.base_vertex;
        if (low < 0 || high >= (1 << 23)) return nullptr;
        const uint32_t first = uint32_t(low) * 28, end = uint32_t(high + 1) * 28;
        const uint32_t bytes = end - first;
        if (bytes < 128 * 1024 || bytes > 2 * 1024 * 1024 || first < s.first || end > s.size ||
            !ContainedUploads::FitsFetches(a, vs, s, min, max, first, end, true)) return nullptr;
        stats.requested += bytes;
        if (!enabled || !unchanged || ShadowFailed()) return nullptr;
        const auto* from = s.data + (first - s.first);
        const auto& table = views_->tables[views_->writing ^ 1];
        for (const auto& e : table.entries[ShadowBucket(from, bytes)]) {
            if (e.source != from || e.bytes != bytes) continue;
            uint32_t no_arm = 0;
            if (!unchanged(from, bytes, e.epoch, no_arm)) return nullptr;
            const auto& block = table.blocks[e.block];
            for (size_t i = 0; i < count_; ++i) if (blocks_[i] == block) {
                const uintptr_t offset = uintptr_t(e.owned) - uintptr_t(block->data);
                if (offset % 4 || !block->Fits(offset, bytes)) return nullptr;
                if (!(stats.sample++ & 63)) {
                    stats.audited += bytes;
                    if (std::memcmp(e.owned, from, bytes)) {
                        proof_failed.store(true, std::memory_order_relaxed);
                        return nullptr;
                    }
                }
                if (!pins[i]) pins[i] = blocks_[i];
                origin = uint32_t(offset) - first;
                ++stats.hits;
                stats.direct += bytes;
                return blocks_[i].get();
            }
        }
        return nullptr;
    }
    std::shared_ptr<CaptureMapping> AcquireMapping() override {
        for (size_t i = 0; i < count_; ++i)
            if (blocks_[i].use_count() == 1) return blocks_[i];
        return {};
    }
    const Block* Pin(const DrawArgs& a, const ShaderInfo& vs, Pins& pins, uint32_t& origin,
                     bool include_small = false, bool include_stride36 = false) const {
        if (!a.streams || !a.vertex_parent || !a.snapshot || a.fenced || !a.indices || a.index32 ||
            !a.count || a.index_min16 > a.index_max16 || a.index_max16 == 0xffff ||
            vs.unknown || vs.memexport || !vs.straight_vertex_flow || vs.fetch_anywhere ||
            vs.fetches.empty() || vs.fetches.size() > 32) return nullptr;
        const auto& s = a.streams[0];
        // Static captures already own smaller slices. Ordinary CPU spans still
        // have to miss the mapping lookup below and use the upload ring.
        const size_t minimum = include_small ? CaptureSpanCache::kContainmentMinimum : 128 * 1024;
        const bool strip = include_stride36 && a.prim == kPrimTriangleStrip && a.count >= 3;
        const bool skin24 = strip && include_small && s.fetch.stride == 24;
        const bool city36 = strip && s.fetch.stride == 36;
        if (!s.data || (s.fetch.stride != 28 && !city36 && !skin24) || s.size <= s.first || s.size - s.first < minimum ||
            s.first % 4 || s.size % 4) return nullptr;
        unsigned candidates = candidates_[(uintptr_t(s.data) / kRegion) % candidates_.size()];
        if (!candidates) return nullptr;
        for (size_t i = 1; i < vs.fetches.size(); ++i) {
            const auto& t = a.streams[i];
            if (t.data != s.data || t.first != s.first || t.size != s.size || t.fetch.stride != s.fetch.stride) return nullptr;
        }
        bool needs_tail;
        if (city36 || skin24) {
            const auto count = vs.fetches.size();
            if (!(skin24 ? SkinnedStrip24(a, count) : CityStrip36(a, count)) ||
                !ContainedUploads::FitsFetches(a, vs, s, a.index_min16, a.index_max16, s.first, s.size)) return nullptr;
            needs_tail = count > 2;
        } else {
            needs_tail = !ContainedUploads::FitsFetches(a, vs, s, a.index_min16, a.index_max16, s.first, s.size, true);
            if (needs_tail && (!PackedMaterial(a, vs) ||
                               !ContainedUploads::FitsFetches(a, vs, s, a.index_min16, a.index_max16, s.first, s.size)))
                return nullptr;
        }
        for (; candidates; candidates &= candidates - 1) {
            const auto i = std::countr_zero(candidates);
            const auto& block = blocks_[i];
            const uintptr_t offset = uintptr_t(s.data) - uintptr_t(block->data);
            if (offset % 4 || !block->Fits(offset, s.size - s.first) || (needs_tail && block->tail_padding != 12)) continue;
            if (!pins[i]) pins[i] = block;
            origin = uint32_t(offset) - s.first;
            return block.get();
        }
        return nullptr;
    }
private:
    struct ShadowEntry {
        const uint8_t *source, *owned;
        uint64_t epoch;
        uint32_t bytes, block;
    };
    struct ShadowTable {
        std::array<std::shared_ptr<CaptureMapping>, StaticMeshStorage::kMaxBlocks> blocks;
        std::array<std::array<ShadowEntry, 4>, 512> entries{};
    };
    struct Views {
        ShadowTable tables[2];
        unsigned writing = 0;
        std::atomic<bool> ready{false};
    };
    static size_t ShadowBucket(const uint8_t* from, size_t bytes) {
        return ((uintptr_t(from) ^ bytes) * 0x9e3779b97f4a7c15ull) >> 55;
    }
    std::unique_ptr<Views> views_;
    // Six interleaved declarations in frames 13758 and 21213. Positions and
    // normals fit all four raw loads. At offsets 24/28/32, half2 and RGBA8
    // consume only the first DWORD and need up to 12 padded bytes for the rest.
    static bool CityStrip36(const DrawArgs& a, size_t count) {
        auto field = [&](size_t i, uint32_t offset, uint32_t format, uint32_t swizzle) {
            const auto& s = a.streams[i];
            return s.endian == 2 && s.fetch.address == offset && s.fetch.format == format && s.fetch.swizzle == swizzle;
        };
        if (count < 2 || count > 6 || !field(0, 0, 0xf9, 0xa88) || !field(1, 12, 0x47, 0xa88)) return false;
        if (count == 2) return true;
        if (count == 3) return field(2, 24, 0xdf, 0xb01);
        if (!field(2, 16, 0x47, 0xa88) || !field(3, 24, 0xdf, 0xb01)) return false;
        if (count == 4) return true;
        if (field(4, 28, 0xdf, 0xb01)) return count == 5 || field(5, 32, 0xdf, 0xb01);
        return count == 6 && field(4, 28, 0x86, 0x688) && field(5, 32, 0x06, 0x688);
    }

    // VertexFetch issues four DWORD loads. Only offsets 16, 20 and 24 in this
    // declaration can read past the last vertex. RGBA8 and half2 consume only
    // w.x, so the other three loads may land in an initialized 12-byte tail.
    static bool PackedMaterial(const DrawArgs& a, const ShaderInfo& vs) {
        constexpr VertexFetchConstant layout[] = {
            {0, 28, 0xf9, 0xa88}, {12, 28, 0x47, 0xa88}, {20, 28, 0xdf, 0xb01},
            {24, 28, 0xdf, 0xb01}, {16, 28, 0x06, 0x60a},
        };
        if (vs.fetches.size() != std::size(layout)) return false;
        for (size_t i = 0; i < std::size(layout); ++i) {
            const auto& stream = a.streams[i];
            if (stream.endian != 2 || stream.fetch.address != layout[i].address ||
                stream.fetch.format != layout[i].format || stream.fetch.swizzle != layout[i].swizzle) return false;
        }
        return true;
    }

    // Index the fixed mappings once at device creation. A region can contain
    // multiple blocks or alias a distant address. Check each candidate's exact
    // range and padding in registration order before retaining it.
    static_assert(kCapacity <= 16);
    static constexpr size_t kRegion = 1u << 20;
    std::array<uint16_t, 4096> candidates_{};
    Pins blocks_;
    size_t count_ = 0;
};

} // namespace gpu
