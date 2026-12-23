#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <vector>

#if defined(_WIN32) && defined(__clang__) && defined(__x86_64__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "gpu/capture_arena.h"

namespace gpu {

struct Shader;
struct StreamFetch;

// Only a continuous write watch from before this parent began can establish that
// a fresh read would match the parent's immutable copy. Never borrow guest bytes.
struct CaptureWriteWatch {
    uint64_t (*epoch)() noexcept;
    bool (*unchanged)(const uint8_t*, size_t, uint64_t, uint32_t&) noexcept;
    uint32_t arm_pages = 0;
    bool verify_all = true;
    uint64_t checks = 0, mismatches = 0;
    uint64_t exact = 0, contained = 0, verified = 0, skipped = 0;
    bool allow_proven_overflow = false;
    uint64_t extra_exact = 0, extra_contained = 0;
};

// Append-only mappings per device. Eviction releases only the producer reference.
// Live arenas and the graphics fence pins keep retired contents immutable.
struct StaticMeshStorage {
    struct Block {
        std::shared_ptr<CaptureMapping> mapping;
        size_t used = 0;
        uint64_t serial = 0;
    };
    struct Entry {
        const uint8_t *source = nullptr, *base = nullptr, *owned = nullptr;
        uint32_t stride = 0, first = 0;
        size_t bytes = 0;
        uint64_t serial = 0, epoch = 0;
        uint8_t until_audit = 0xff;
    };
    // Keep at least half the full pool outside the static ring for active uploads
    // and retiring frames. Smaller pools keep their original four-slot limit.
    static constexpr size_t kMaxBlocks = 8;
    // Thousands of strips can stay visible across a city pan. Give them
    // more lookup buckets without reserving any more mapped vertex bytes.
    explicit StaticMeshStorage(bool full_pool, bool city = false)
        : block_mask(full_pool ? kMaxBlocks - 1 : 3), entries(city ? 32768 : 8192) {}
    size_t Slot(uint64_t serial) const noexcept { return serial & block_mask; }
    const size_t block_mask;
    std::array<Block, kMaxBlocks> blocks;
    std::vector<Entry> entries;
    uint64_t serial = 0;
    uint32_t audits = 0;
};

// CPU copies only. The device owns the lookup and the last eight append-only
// blocks. Each replay parent pins the blocks it reads, including after eviction.
struct StaticIndexStorage {
    struct Span {
        const uint8_t* source = nullptr;
        uint8_t* owned = nullptr;
        uint32_t bytes = 0, endian = 0;
        uint16_t lo = 0, hi = 0;
        uint8_t hits = 0;
        bool requested = false;
    };
    struct Entry : Span {
        uint64_t epoch = 0, serial = 0;
        uint8_t until_audit = 0xff;
    };
    struct Block : CaptureMapping {
        std::unique_ptr<uint8_t[]> storage{new uint8_t[CaptureArena::kBlockBytes]};
        size_t used = 0;
        uint64_t serial = 0;
        explicit Block(uint64_t id) : serial(id) { data = storage.get(); capacity = CaptureArena::kBlockBytes; }
    };
    std::array<Entry, 8192> table{};
    std::array<std::shared_ptr<Block>, 8> blocks;
    uint64_t serial = 0, audits = 0;
};

// Producer-only lookup metadata for one pending parent. The existing arena owns
// every returned byte through all child readers; End closes lookups, not ownership.
class CaptureSpanCache {
public:
    static constexpr size_t kEntries = 8192, kWays = 4, kMaxStreams = 256;
    static constexpr uint64_t kMaxWork = 256ull << 20;
    // Dense world passes can reference over 265 MiB of vertex data. Each
    // reuse charges both operands. Only already-protected spans can use
    // this second allowance, with no new page watches or comparison reads.
    static constexpr uint64_t kProvenWork = 416ull << 20;
    struct Key {
        const uint8_t* base = nullptr;
        uint32_t stride = 0, first = 0, end = 0;
        bool operator==(const Key&) const = default;
    };
    struct Held { const uint8_t* data = nullptr; bool reused = false; };
    struct Totals {
        // Vertex bytes only. Copies include abandoned attempts and successful
        // ordinary fallbacks; reused bytes commit only with a complete draw.
        uint64_t copied_bytes = 0, reused_bytes = 0, work_bytes = 0;
        uint64_t hits = 0, misses = 0, differences = 0, budget_skips = 0;
        // Counts span attempts. A comparison denial followed by an arena denial can describe the same span.
        uint64_t budget_denied_bytes = 0, arena_denials = 0, arena_denied_bytes = 0, credited_work_bytes = 0;
        uint64_t fallbacks = 0, segmented_draws = 0;
        // Span sizes, not the two-operand work charge. Hits can still be abandoned by a later fallback.
        uint64_t transferred_bytes = 0, transferred_hits_bytes = 0;
        uint64_t index_reused_bytes = 0;
    } totals;
    struct ContainmentTotals {
        uint64_t parents = 0, sampled = 0, ended = 0;
        uint64_t miss_copies = 0, miss_bytes = 0, small_copies = 0, small_bytes = 0;
        uint64_t candidates = 0, candidate_bytes = 0, equal = 0, equal_bytes = 0, different = 0;
        uint64_t work_bytes = 0, budget_skips = 0, budget_bytes = 0, evictions = 0;
    };
    static constexpr size_t kContainmentMinimum = 4096;
    static constexpr uint64_t kContainmentWork = 64ull << 20;

    // Opt-in measurement only. It compares newly copied owned bytes, never
    // changes capture decisions, and allocates nothing while disabled.
    bool EnableContainmentProbe() noexcept {
        if (arena_ || (containment_ && containment_->reuse)) return false;
        if (!containment_) containment_.reset(new (std::nothrow) ContainmentProbe);
        return bool(containment_);
    }
    bool EnableContainmentReuse() noexcept {
        if (arena_ || containment_) return false;
        containment_.reset(new (std::nothrow) ContainmentProbe);
        if (containment_) containment_->reuse = true;
        return bool(containment_);
    }
    const ContainmentTotals* ContainmentStats() const noexcept {
        return containment_ ? &containment_->totals : nullptr;
    }
    bool HasContainmentReuse() const noexcept { return containment_ && containment_->reuse; }
    static bool WideComparisonAvailable() noexcept {
#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
        static const bool available = IsProcessorFeaturePresent(PF_AVX512F_INSTRUCTIONS_AVAILABLE) != 0;
        return available;
#else
        return false;
#endif
    }
    void SetWideComparison(bool enable) noexcept { wide_ = enable && WideComparisonAvailable(); }
    void SetWriteWatch(CaptureWriteWatch* watch) noexcept {
        watch_ = watch;
        parent_epoch_ = 0; // wait for a new arena generation before trusting any span
    }
    struct StaticTotals {
        uint64_t hits = 0, saved = 0, inserted = 0, audited = 0, rejected = 0, full = 0;
    } meshes;
    void SetStaticMeshes(bool enabled) noexcept { static_meshes_ = enabled; }
    bool StaticMeshesActive() const noexcept { return static_meshes_ && watch_ && !watch_->mismatches; }

    using IndexSpan = StaticIndexStorage::Span;
    // A hit needs continuous protection from the original read. Only a fresh
    // capture may use a newer epoch. Never return borrowed indices or bounds.
    StaticIndexStorage::Entry* CityIndices(const uint8_t* source, uint32_t bytes, uint32_t endian) noexcept {
        if (!arena_ || !parent_epoch_ || !StaticMeshesActive() || !arena_->Source() ||
            !arena_->Source()->allow_static || !arena_->Source()->full_static_pool ||
            !Trusted() || watch_->verify_all || byte_limit_ != SIZE_MAX || remaining_credit_ ||
            !source || bytes < 512 || bytes > 32768 || endian > 1 ||
            bytes > UINTPTR_MAX - uintptr_t(source) || bytes * 2 > kIndexWork - index_work_) return nullptr;
        try {
            auto& cache = arena_->Source()->city_indices;
            if (!cache) cache = std::make_shared<StaticIndexStorage>();
            const uint64_t hash = (uintptr_t(source) >> 1) * 2654435761u ^ uint64_t(bytes) * 3711935;
            auto& entry = cache->table[(hash >> 16) % cache->table.size()];
            auto& block = cache->blocks[entry.serial % cache->blocks.size()];
            uint32_t no_arm = 0;
            if (block && block->serial == entry.serial && entry.owned && entry.source == source &&
                entry.bytes == bytes && entry.endian == endian && entry.epoch <= parent_epoch_ &&
                watch_->unchanged(source, bytes, entry.epoch, no_arm)) {
                index_work_ += bytes * 2;
                if (entry.until_audit == 0xff || !entry.until_audit) {
                    if (std::memcmp(source, entry.owned, bytes)) {
                        RejectProof();
                        return nullptr;
                    }
                    entry.until_audit = entry.until_audit == 0xff ? uint8_t(64 - (cache->audits++ & 63)) : 64;
                }
                --entry.until_audit;
                arena_->Retain(block, block->used, bytes);
                totals.index_reused_bytes += bytes;
                return &entry;
            }
            if (bytes > city_seed_bytes_) return nullptr;
            const auto limit = std::min(city_pages_, watch_->arm_pages);
            auto left = limit;
            const bool protected_now = watch_->unchanged(source, bytes, parent_epoch_, left);
            watch_->arm_pages -= limit - left;
            city_pages_ -= limit - left;
            if (!protected_now) return nullptr;
            entry = {{source, nullptr, bytes, endian}, parent_epoch_};
            return &entry;
        } catch (const std::bad_alloc&) { return nullptr; }
          catch (const std::length_error&) { return nullptr; }
    }
    void SaveCityIndices(StaticIndexStorage::Entry& entry, const uint8_t* checked, uint16_t lo, uint16_t hi) noexcept {
        if (!checked || entry.owned || lo > hi || hi == UINT16_MAX || entry.bytes > city_seed_bytes_) return;
        auto& cache = *arena_->Source()->city_indices;
        auto* block = cache.blocks[cache.serial % cache.blocks.size()].get();
        if (!block || !block->Fits(block->used, entry.bytes)) {
            if (cache.serial == UINT64_MAX) return;
            try {
                auto next = std::make_shared<StaticIndexStorage::Block>(cache.serial + 1);
                block = next.get();
                cache.blocks[++cache.serial % cache.blocks.size()] = std::move(next);
            } catch (const std::bad_alloc&) { return; }
        }
        auto* copy = block->AppendPadded(block->used, entry.bytes);
        std::memcpy(copy, checked, entry.bytes);
        entry.owned = copy;
        entry.lo = lo;
        entry.hi = hi;
        entry.serial = block->serial;
        city_seed_bytes_ -= entry.bytes;
    }

    // One direct vertex hint per existing actor index slot. No city table or
    // command pointer. The descriptor view always belongs to a committed peer.
    struct ActorSlot : IndexSpan {
        const StreamFetch* descriptors = nullptr;
        const Shader* shader = nullptr;
        uint32_t size = 0;
        int32_t base_vertex = 0;
        uint16_t entry = 0;
        uint8_t attributes = 0;
    };
    static_assert(kEntries <= UINT16_MAX);

    ActorSlot& ActorSlotFor(const uint8_t* source, uint32_t bytes) noexcept {
        return indices_[(Bucket(source, bytes) / kWays) % indices_.size()];
    }
    bool LocateActor(ActorSlot& slot, Key key, const uint8_t* vertex) noexcept {
        // The title supplies zero-based interleaved input. The held descriptor
        // can start later than zero after the original bounded index scan.
        if (!key.base || key.stride != 24 || key.end <= key.first ||
            key.end > UINTPTR_MAX - uintptr_t(key.base)) return false;
        const auto* src = key.base + key.first;
        const size_t bucket = Bucket(src, key.end - key.first);
        for (size_t i = 0; i < kWays; ++i) {
            const auto& e = entries_[bucket + i];
            if (e.generation != generation_ || e.owned != vertex || e.source != src || !(e.key == key)) continue;
            slot.entry = uint16_t(bucket + i);
            return true;
        }
        return false;
    }
    bool ProveActor(ActorSlot& slot, Key key, const uint8_t* vertex) noexcept {
        if (slot.entry >= kEntries || !key.base || key.stride != 24 || key.end <= key.first ||
            key.end > UINTPTR_MAX - uintptr_t(key.base)) return false;
        const auto& e = entries_[slot.entry];
        // One attribute view per index slot. A collision, a replaced vertex entry,
        // or an audit always returns to CopyDraw without consuming a work charge.
        if (!arena_ || !parent_epoch_ || !StaticMeshesActive() || !arena_->Source() ||
            !arena_->Source()->allow_static || !arena_->Source()->full_static_pool ||
            !Trusted() || watch_->verify_all || byte_limit_ != SIZE_MAX || remaining_credit_ ||
            (containment_ && !containment_->reuse) || !TryIndices() || !(slot.hits & 63) ||
            (watch_->checks & 63) == 63 || !slot.owned || !slot.source ||
            slot.bytes > (kIndexWork - index_work_) / 2 ||
            e.generation != generation_ || e.owned != vertex || !(e.key == key) ||
            e.source != key.base + key.first || e.bytes != key.end - key.first || e.bytes < kContainmentMinimum ||
            !arena_->Contains(slot.owned, slot.bytes) || !arena_->Contains(e.owned, e.bytes)) return false;
        uint32_t no_arm = 0;
        if (!watch_->unchanged(slot.source, slot.bytes, parent_epoch_, no_arm)) return false;
        if (e.bytes <= (kMaxWork - work_) / 2) {
            if (!watch_->unchanged(e.source, e.bytes, parent_epoch_, no_arm)) return false;
            const auto work = 2 * e.bytes;
            ++watch_->checks;
            work_ += work;
            totals.work_bytes += work;
            watch_->exact += work;
            RecordSkipped(work, false);
        } else if (!ProvenOverflow(e.source, e.bytes, false)) return false;
        ++index_attempts_;
        ++index_hits_;
        ++slot.hits;
        index_work_ += 2 * slot.bytes;
        totals.index_reused_bytes += slot.bytes;
        ++totals.hits;
        Commit(e.bytes);
        return true;
    }

    // Actor strips use the existing one-parent table and the same work limit.
    bool TryIndices() const noexcept { return index_attempts_ < 32 || index_hits_ >= 4; }
    IndexSpan* FindIndices(const uint8_t* source, uint32_t bytes, uint32_t endian) noexcept {
        ++index_attempts_;
        if (!arena_ || !parent_epoch_ || !StaticMeshesActive() || !Trusted() || watch_->verify_all ||
            byte_limit_ != SIZE_MAX || !source || bytes < 2048 || bytes > 16384 || endian > 1 ||
            bytes > UINTPTR_MAX - uintptr_t(source)) return nullptr;
        auto& slot = ActorSlotFor(source, bytes);
        uint32_t no_arm = 0;
        if (!slot.source) {
            if (bytes > kIndexStorage - index_storage_) return nullptr;
            if (watch_->unchanged(source, bytes, parent_epoch_, no_arm)) return &slot;
            slot = {source, nullptr, bytes, endian};
            return nullptr;
        }
        if (slot.source != source || slot.bytes != bytes || slot.endian != endian) return nullptr;
        if (!slot.owned) {
            // Only repeated strips qualify. Use up to four pages of the original watch
            // budget. New protection can only benefit a later parent.
            if (!slot.requested && index_pages_ && watch_->arm_pages) {
                slot.requested = true;
                const auto limit = std::min(index_pages_, watch_->arm_pages);
                auto left = limit;
                watch_->unchanged(source, bytes, parent_epoch_, left);
                index_pages_ -= limit - left;
                watch_->arm_pages -= limit - left;
            }
            return nullptr;
        }
        if (bytes * 2 > kIndexWork - index_work_ || !arena_->Contains(slot.owned, bytes)) return nullptr;
        index_work_ += bytes * 2;
        if (!watch_->unchanged(source, bytes, parent_epoch_, no_arm)) return nullptr;
        if ((slot.hits++ & 63) == 0 && std::memcmp(slot.owned, source, bytes)) {
            RejectProof();
            return nullptr;
        }
        ++index_hits_;
        totals.index_reused_bytes += bytes;
        return &slot;
    }
    void SaveIndices(IndexSpan& slot, const uint8_t* source, uint32_t bytes, uint32_t endian,
                     const uint8_t* checked, uint16_t lo, uint16_t hi) {
        if (slot.owned || lo > hi || !arena_ || bytes > kIndexStorage - index_storage_) return;
        try {
            auto copy = arena_->Append(bytes);
            std::memcpy(copy.data(), checked, bytes);
            slot = {source, copy.data(), bytes, endian, lo, hi};
            index_storage_ += bytes;
        } catch (const std::bad_alloc&) { /* the draw still has its private copy */ }
    }

    void Begin(CaptureArena& arena, bool use_containing = true, size_t byte_limit = SIZE_MAX,
               uint64_t max_work_credit = 0) noexcept {
        arena_ = &arena;
        parent_epoch_ = watch_ ? watch_->epoch() : 0;
        if (index_attempts_) indices_.fill({});
        index_attempts_ = index_hits_ = index_work_ = index_storage_ = 0;
        index_pages_ = 4;
        city_seed_bytes_ = 512u << 10;
        city_pages_ = 8;
        // Skip a run of ineligible sources next time. An exhausted page
        // budget keeps the position so the next parent can finish the span.
        if (late_pages_) late_start_ = late_probes_ ? 0 : late_seen_;
        late_seen_ = 0;
        late_pages_ = 4;
        late_probes_ = 16;
        proven_work_ = 0;
        movable_ = contained_movable_ = 0;
        // Fence parents and bounded arenas keep their original accounting.
        reserve_ = use_containing && !max_work_credit && byte_limit == SIZE_MAX ? 2 * kTransfer : 0;
        mapped_city_ = reserve_ && arena.Source() && arena.Source()->map_city_streams;
        mesh_pages_ = mapped_city_ ? 768 : reserve_ ? 48 : 0;
        mesh_probes_ = mapped_city_ ? 128 : 16;
        byte_limit_ = byte_limit;
        work_ = 0;
        remaining_credit_ = max_work_credit;
        if (++generation_ == 0) {
            for (auto& entry : entries_) entry.generation = 0;
            generation_ = 1;
        }
        if (containment_) containment_->Begin(arena, use_containing);
    }
    void End() noexcept {
        if (containment_) containment_->End();
        // Close descriptor references before any parent can retire.
        if (index_attempts_) {
            indices_.fill({});
            index_attempts_ = 0;
        }
        arena_ = nullptr;
    }
    bool ActiveFor(const CaptureArena* arena) const noexcept { return arena && arena_ == arena; }
    void ResetWindow() noexcept {
        totals = {};
        if (containment_) containment_->totals = {};
    }  // never resets an active parent's work, sampling or lookup state

    Held Hold(Key key, const uint8_t* source, size_t bytes) {
        if (!arena_ || !key.base || !source || !bytes || key.stride < 4 || key.end < key.first ||
            key.end - key.first != bytes || uintptr_t(source) < uintptr_t(key.base) ||
            uintptr_t(source) - uintptr_t(key.base) > key.first || bytes > UINTPTR_MAX - uintptr_t(source)) return {};
        const size_t first = Bucket(source, bytes);
        size_t same = kWays, vacant = kWays;
        for (size_t i = 0; i < kWays; ++i) {
            const auto& entry = entries_[first + i];
            if (entry.generation != generation_) { if (vacant == kWays) vacant = i; }
            else if (entry.key == key && entry.source == source && entry.bytes == bytes) { same = i; break; }
        }
        const bool exact_miss = same == kWays || !arena_->Contains(entries_[first + same].owned, bytes);
        if (!exact_miss) {
            if (bytes <= (kMaxWork - work_) / 2) {
                work_ += 2 * bytes;
                totals.work_bytes += 2 * bytes;
                const uint8_t* owned = entries_[first + same].owned;
                if (Matches(source, owned, bytes, false)) {
                    ++totals.hits;
                    if (containment_ && !containment_->reuse) containment_->Record(key, source, owned, bytes, false, wide_);
                    return {owned, true};
                }
                ++totals.differences;
            } else {
                bool unprotected = false;
                const uint8_t* owned = entries_[first + same].owned;
                if (ProvenOverflow(source, bytes, false, &unprotected)) {
                    ++totals.hits;
                    return {owned, true};
                }
                if (unprotected && Transfer(movable_, bytes)) {
                    if (EqualBytes(source, owned, bytes, wide_)) {
                        // Late repeats can miss the ordinary watch. Request protection for
                        // later parents only, using at most four pages of the current budget.
                        if (bytes >= (32u << 10) && late_pages_ && late_probes_ && watch_->arm_pages &&
                            static_meshes_ && arena_->Source() && arena_->Source()->allow_static &&
                            arena_->Source()->full_static_pool && ++late_seen_ > late_start_) {
                            --late_probes_;
                            const auto limit = std::min<uint32_t>(watch_->arm_pages, late_pages_);
                            auto left = limit;
                            watch_->unchanged(source, bytes, parent_epoch_, left);
                            late_pages_ -= uint8_t(limit - left);
                            watch_->arm_pages -= limit - left;
                        }
                        totals.transferred_hits_bytes += bytes;
                        ++totals.hits;
                        return {owned, true};
                    }
                    ++totals.differences;
                } else {
                    ++totals.budget_skips;
                    totals.budget_denied_bytes += bytes;
                }
            }
        } else ++totals.misses;
        // Append is transactional. A failed optional attempt leaves earlier
        // slices/cache entries intact and the caller takes complete fallback.
        const uint8_t* owned = nullptr;
        const bool wider_lookup = HasContainmentReuse() && containment_->arena && bytes >= kContainmentMinimum;
        ContainmentProbe::Match match;
        if (wider_lookup) {
            match = containment_->Find(key, source);
            if (exact_miss) {
                const uint64_t before = containment_->work;
                owned = containment_->Compare(match, key, source, bytes, kMaxWork - work_, wide_, this);
                const uint64_t charged = containment_->work - before;
                totals.work_bytes += charged;
                work_ += charged;
            }
        }
        bool reused = owned != nullptr;
        if (!owned) {
            if (arena_->Used() > byte_limit_ || bytes > byte_limit_ - arena_->Used()) {
                ++totals.arena_denials;
                totals.arena_denied_bytes += bytes;
                return {};
            }
            if (static_meshes_ && exact_miss && parent_epoch_ && arena_->Source() &&
                arena_->Source()->allow_static && Trusted() &&
                bytes >= kContainmentMinimum && bytes <= (2u << 20) &&
                !((uintptr_t(source) | bytes | key.first | key.stride) & 3))
                owned = StaticMesh(key, source, bytes, first, reused);
            if (!owned) {
                auto slice = arena_->AppendStream(bytes, key.stride);
                std::memcpy(slice.data(), source, bytes);
                owned = slice.data();
            }
            if (!reused) totals.copied_bytes += bytes;
            if (wider_lookup) containment_->Publish(match, key, owned);
            else if (containment_ && !containment_->reuse) containment_->Record(key, source, owned, bytes, exact_miss, wide_);
        }
        uint8_t& next = next_[first / kWays];
        const size_t way = same != kWays ? same : vacant != kWays ? vacant : next;
        entries_[first + way] = {key, source, owned, bytes, generation_};
        if (same == kWays) next = uint8_t((way + 1) % kWays);
        return {owned, reused};
    }
    void Commit(uint64_t reused_bytes) noexcept {
        totals.reused_bytes += reused_bytes;
        ++totals.segmented_draws;
        // A whole draw now owns these exact bytes. Failed comparisons and hits abandoned during a
        // partial draw still consume work. Total comparisons cannot exceed kMaxWork plus the release credit.
        if (remaining_credit_ && reused_bytes) {
            const uint64_t credit = std::min({remaining_credit_, work_, 2 * reused_bytes});
            work_ -= credit;
            remaining_credit_ -= credit;
            totals.credited_work_bytes += credit;
        }
    }
    void Fallback(size_t copied_bytes) noexcept { totals.copied_bytes += copied_bytes; ++totals.fallbacks; }

private:
    bool Trusted() const noexcept {
        if (!watch_->mismatches && arena_->Source() && arena_->Source()->proof_failed.load(std::memory_order_relaxed))
            ++watch_->mismatches;
        return !watch_->mismatches;
    }
    void RejectProof() const noexcept {
        ++watch_->mismatches;
        if (arena_->Source()) arena_->Source()->proof_failed.store(true, std::memory_order_relaxed);
    }
    // A hit needs protection continuously since the saved copy, not just this frame.
    // Re-arming after a write cannot revive an older entry.
    const uint8_t* StaticMesh(Key key, const uint8_t* source, size_t bytes, size_t bucket, bool& reused) {
        auto& pool = *arena_->Source();
        if (!pool.meshes) pool.meshes = std::make_shared<StaticMeshStorage>(pool.full_static_pool, pool.map_city_streams);
        auto& store = *pool.meshes;
        if (store.entries.size() != kEntries) bucket = Bucket(source, bytes, store.entries.size());
        auto* victim = &store.entries[bucket];
        for (size_t i = 0; i < kWays; ++i) {
            auto& e = store.entries[bucket + i];
            if (e.serial < victim->serial) victim = &e;
            if (!e.serial || e.source != source || e.bytes != bytes || e.base != key.base ||
                e.first != key.first || e.stride != key.stride) continue;
            victim = &e;
            auto& block = store.blocks[store.Slot(e.serial)];
            uint32_t no_arm = 0;
            if (block.serial != e.serial || e.epoch > parent_epoch_ ||
                !watch_->unchanged(source, bytes, e.epoch, no_arm)) break;
            // Draw order can repeat on a multiple of 64. Audit each entry independently.
            if (e.until_audit == 0xff || !e.until_audit || watch_->verify_all) {
                meshes.audited += bytes;
                if (!EqualBytes(source, e.owned, bytes, wide_)) {
                    RejectProof();
                    return nullptr;
                }
                // Spread the second round across frames even when a whole scene loads together.
                e.until_audit = e.until_audit == 0xff ? uint8_t(64 - (store.audits++ & 63)) : 64;
            }
            --e.until_audit;
            arena_->Retain(block.mapping, block.used, bytes);
            ++meshes.hits;
            meshes.saved += bytes;
            reused = true;
            return e.owned;
        }
        uint32_t no_arm = 0;
        if (!watch_->unchanged(source, bytes, parent_epoch_, no_arm)) {
            meshes.rejected += bytes;
            // Many city strips occur only once per parent and miss the usual
            // repeat check. On the full city pool start both building formats
            // on first sight. Smaller pools still sample rotating buckets.
            // Even a successful request helps only subsequent parents.
            const bool candidate = mapped_city_ ? key.stride == 28 || key.stride == 36 :
                key.stride == 28 && bytes >= (8u << 10) && ((bucket / kWays + generation_) & 3) == 0;
            if (candidate && watch_->arm_pages > 32 && mesh_pages_ && mesh_probes_ &&
                !watch_->verify_all && watch_->allow_proven_overflow && pool.full_static_pool) {
                --mesh_probes_;
                const auto limit = std::min(mesh_pages_, watch_->arm_pages - 32);
                auto left = limit;
                watch_->unchanged(source, bytes, parent_epoch_, left);
                mesh_pages_ -= limit - left;
                watch_->arm_pages -= limit - left;
            }
            return nullptr;
        }
        auto* block = &store.blocks[store.Slot(store.serial)];
        if (!block->mapping || !block->mapping->Fits(block->used, bytes)) {
            auto mapping = pool.AcquireMapping();
            if (!mapping || !mapping->Fits(0, bytes) || store.serial == UINT64_MAX) {
                meshes.full += bytes;
                return nullptr;
            }
            ++store.serial;
            block = &store.blocks[store.Slot(store.serial)];
            *block = {std::move(mapping), 0, store.serial};
        }
        auto* dst = block->mapping->AppendPadded(block->used, bytes);
        std::memcpy(dst, source, bytes);
        arena_->Retain(block->mapping, block->used, bytes);
        *victim = {source, key.base, dst, key.stride, key.first, bytes, block->serial, parent_epoch_};
        meshes.inserted += bytes;
        return dst;
    }

    // Only after ProvenOverflow reports an unprotected span and confirms
    // the protected allowance has room. Move a skipped exact charge there,
    // replacing it with a real two-operand comparison in the ordinary limit.
    bool Transfer(uint64_t& movable, size_t bytes) noexcept {
        if (bytes > (512u << 10) || bytes > movable / 2) return false;
        const uint64_t work = 2 * bytes;
        movable -= work;
        proven_work_ += work;
        totals.work_bytes += work;
        watch_->extra_exact += work;
        totals.transferred_bytes += bytes;
        return true;
    }

    // Only continuous protection can skip the comparison. Report an unprotected
    // span to the caller only if a previously skipped charge can fit here.
    // Never arm a page or transfer a scheduled audit.
    bool ProvenOverflow(const uint8_t* source, size_t bytes, bool contained, bool* unprotected = nullptr) noexcept {
        // Large city passes can reference 460 MiB in one parent. Raise only
        // the proof allowance. The limit for actual byte comparisons stays fixed.
        const uint64_t limit = mapped_city_ ? 1024ull << 20 : kProvenWork;
        if (!parent_epoch_ || !watch_->allow_proven_overflow || watch_->verify_all || !Trusted() ||
            bytes > (limit - proven_work_) / 2) return false;
        uint32_t no_arm = 0;
        if (bytes < kContainmentMinimum || !watch_->unchanged(source, bytes, parent_epoch_, no_arm)) {
            if (unprotected) *unprotected = true;
            return false;
        }
        if ((++watch_->checks & 63) == 0) return false;
        const uint64_t work = 2 * bytes;
        proven_work_ += work;
        totals.work_bytes += work;
        watch_->skipped += work;
        (contained ? watch_->contained : watch_->exact) += work;
        (contained ? watch_->extra_contained : watch_->extra_exact) += work;
        return true;
    }

    bool Matches(const uint8_t* source, const uint8_t* owned, size_t bytes, bool contained) noexcept {
        if (!parent_epoch_ || bytes < kContainmentMinimum || !Trusted() ||
            !watch_->unchanged(source, bytes, parent_epoch_, watch_->arm_pages))
            return EqualBytes(source, owned, bytes, wide_);

        const uint64_t work = 2 * bytes;
        (contained ? watch_->contained : watch_->exact) += work;
        // Keep the parent's logical work budget identical in every mode. Validate
        // every prediction during warmup, then periodically check live hits.
        if (watch_->verify_all || (++watch_->checks & 63) == 0) {
            watch_->verified += work;
            const bool equal = EqualBytes(source, owned, bytes, wide_);
            if (!equal) RejectProof();
            return equal;
        }
        RecordSkipped(work, contained);
        return true;
    }

    void RecordSkipped(uint64_t work, bool contained) noexcept {
        watch_->skipped += work;
        if (!contained && reserve_ && watch_->allow_proven_overflow) {
            const auto charge = std::min(reserve_, work);
            // Spend each skipped charge at most once. Preserve the original
            // exact allocation before funding any contained comparisons.
            const auto exact = reserve_ > kTransfer ? std::min(charge, reserve_ - kTransfer) : 0;
            movable_ += exact;
            contained_movable_ += charge - exact;
            reserve_ -= charge;
        }
    }

#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
    // Compare only complete blocks. The tail can end at the last readable guest byte.
    __attribute__((target("avx512f"))) static bool EqualWide(const uint8_t* a, const uint8_t* b, size_t bytes) {
        using Vector = uint64_t __attribute__((vector_size(64)));
        constexpr size_t block = 4 * sizeof(Vector);
        while (bytes >= block) {
            Vector different{};
            for (size_t offset = 0; offset < block; offset += sizeof(Vector)) {
                Vector left, right;
                std::memcpy(&left, a + offset, sizeof(left));
                std::memcpy(&right, b + offset, sizeof(right));
                different |= left ^ right;
            }
            if (__builtin_reduce_or(different)) return false;
            a += block;
            b += block;
            bytes -= block;
        }
        return !bytes || std::memcmp(a, b, bytes) == 0;
    }
#endif
    static bool EqualBytes(const uint8_t* a, const uint8_t* b, size_t bytes, bool wide) {
#if defined(PF_AVX512F_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
        if (wide && bytes >= 256) return EqualWide(a, b, bytes);
#endif
        return std::memcmp(a, b, bytes) == 0;
    }
    struct ContainmentProbe {
        struct Entry {
            Key key;
            const uint8_t* owned = nullptr;
            uint32_t origin = 0;
            uint64_t generation = 0;
        };
        std::array<Entry, kEntries> entries{};
        std::array<uint8_t, kEntries / kWays> next{};
        ContainmentTotals totals;
        CaptureArena* arena = nullptr;
        uint64_t cadence = 0, generation = 0, work = 0;
        bool reuse = false;
        void Begin(CaptureArena& owner, bool use_containing) noexcept {
            End();
            ++totals.parents;
            if (reuse ? !use_containing : (cadence++ & 63) != 0) return;
            ++totals.sampled;
            arena = &owner;
            work = 0;
            if (++generation == 0) {
                for (auto& entry : entries) entry.generation = 0;
                generation = 1;
            }
        }
        void End() noexcept {
            if (arena) ++totals.ended;
            arena = nullptr;
        }
        static size_t Bucket(const Key& key, uint32_t origin) noexcept {
            uint64_t x = uintptr_t(key.base) ^ (uint64_t(key.stride) << 32) ^ origin;
            x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
            x ^= x >> 27; x *= 0x94D049BB133111EBull;
            return size_t(x ^ (x >> 31)) & (kEntries - kWays);
        }
        struct Match {
            size_t first, same, vacant, containing;
            uint32_t origin;
        };
        Match Find(Key key, const uint8_t* source) const noexcept {
            const uint32_t origin = key.first - uint32_t(uintptr_t(source) - uintptr_t(key.base));
            const size_t first = Bucket(key, origin);
            size_t same = kWays, vacant = kWays, containing = kWays;
            for (size_t i = 0; i < kWays; ++i) {
                const Entry& entry = entries[first + i];
                if (entry.generation != generation) { if (vacant == kWays) vacant = i; continue; }
                if (entry.key.base != key.base || entry.key.stride != key.stride || entry.origin != origin) continue;
                if (entry.key == key) same = i;
                // Exact ranges remain the existing cache's job. Only a strictly
                // larger earlier range is a new containment opportunity.
                else if (entry.key.first <= key.first && entry.key.end >= key.end &&
                         (containing == kWays || entry.key.end - entry.key.first <
                          entries[first + containing].key.end - entries[first + containing].key.first)) containing = i;
            }
            return {first, same, vacant, containing, origin};
        }
        const uint8_t* Compare(const Match& match, Key key, const uint8_t* current, size_t bytes,
                               uint64_t available, bool wide, CaptureSpanCache* cache = nullptr) noexcept {
            if (match.containing == kWays) return nullptr;
            const Entry& entry = entries[match.first + match.containing];
            if (!arena->Contains(entry.owned, entry.key.end - entry.key.first)) return nullptr;
            ++totals.candidates; totals.candidate_bytes += bytes;
            const bool over = bytes > (kContainmentWork - work) / 2 || bytes > available / 2;
            if (over) {
                bool unprotected = false;
                if (cache && cache->ProvenOverflow(current, bytes, true, &unprotected)) {
                    ++totals.equal;
                    totals.equal_bytes += bytes;
                    totals.work_bytes += 2 * bytes;
                    return entry.owned + (key.first - entry.key.first);
                }
                if (!unprotected || !cache->Transfer(cache->contained_movable_, bytes)) {
                    ++totals.budget_skips; totals.budget_bytes += bytes;
                    return nullptr;
                }
            } else {
                work += 2 * bytes;
            }
            totals.work_bytes += 2 * bytes;
            const uint8_t* candidate = entry.owned + (key.first - entry.key.first);
            // The measurement-only probe passes two owned pointers, never guest memory.
            const bool equal = cache && !over ? cache->Matches(current, candidate, bytes, true)
                                              : EqualBytes(current, candidate, bytes, wide);
            if (!equal) {
                ++totals.different;
                return nullptr;
            }
            if (over) cache->totals.transferred_hits_bytes += bytes;
            ++totals.equal; totals.equal_bytes += bytes;
            return candidate;
        }
        void Publish(const Match& match, Key key, const uint8_t* owned) noexcept {
            uint8_t& cursor = next[match.first / kWays];
            const size_t way = match.same != kWays ? match.same : match.vacant != kWays ? match.vacant : cursor;
            if (match.same == kWays && match.vacant == kWays) ++totals.evictions;
            entries[match.first + way] = {key, owned, match.origin, generation};
            if (match.same == kWays) cursor = uint8_t((way + 1) % kWays);
        }
        void Record(Key key, const uint8_t* source, const uint8_t* owned, size_t bytes, bool exact_miss, bool wide) noexcept {
            if (!arena) return;
            const Match match = Find(key, source);
            if (exact_miss) {
                ++totals.miss_copies; totals.miss_bytes += bytes;
                if (bytes < kContainmentMinimum) { ++totals.small_copies; totals.small_bytes += bytes; }
                else if (arena->Contains(owned, bytes)) Compare(match, key, owned, bytes, kContainmentWork, wide);
            }
            Publish(match, key, owned);
        }
    };
    struct Entry {
        Key key;
        const uint8_t* source = nullptr;
        const uint8_t* owned = nullptr;
        size_t bytes = 0;
        uint64_t generation = 0;
    };
    static size_t Bucket(const uint8_t* source, size_t bytes, size_t entries = kEntries) noexcept {
        uint64_t x = uintptr_t(source) ^ (uint64_t(bytes) * 0x9E3779B97F4A7C15ull);
        x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull; x ^= x >> 27;
        return size_t(x) & (entries - kWays);
    }
    std::array<Entry, kEntries> entries_{};
    std::array<uint8_t, kEntries / kWays> next_{};
    CaptureArena* arena_ = nullptr;
    CaptureWriteWatch* watch_ = nullptr;
    uint64_t parent_epoch_ = 0;
    uint64_t proven_work_ = 0;
    static constexpr uint64_t kTransfer = 24ull << 20;
    uint64_t movable_ = 0, contained_movable_ = 0, reserve_ = 0;
    bool wide_ = false;
    bool static_meshes_ = false;
    bool mapped_city_ = false;
    uint16_t late_start_ = 0, late_seen_ = 0;
    size_t byte_limit_ = SIZE_MAX;
    uint64_t generation_ = 0, work_ = 0, remaining_credit_ = 0;
    std::unique_ptr<ContainmentProbe> containment_;
    static constexpr uint32_t kIndexStorage = 256u << 10, kIndexWork = 32u << 20;
    std::array<ActorSlot, 128> indices_{};
    uint32_t index_attempts_ = 0, index_hits_ = 0, index_work_ = 0, index_storage_ = 0, index_pages_ = 0;
    uint32_t city_seed_bytes_ = 0, city_pages_ = 0;
    uint32_t mesh_pages_ = 0, mesh_probes_ = 0;
    uint8_t late_pages_ = 0, late_probes_ = 0;
};

}  // namespace gpu
