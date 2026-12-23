#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace gpu {

// The destination stays in its original upload ring. Workers finishing their draw lists
// copy disjoint pieces of large immutable snapshots before the existing submission join.
class BatchVertexCopies {
    static constexpr size_t kPiece = 64 * 1024;
    static constexpr uint32_t kCapacity = 1024;
    struct Piece {
        uint8_t* dst;
        const uint8_t* src;
        uint32_t next;
    };
    std::array<Piece, kCapacity> pieces_;
    std::atomic<uint32_t> used_{0};
    std::atomic<uint32_t> head_{0};

public:
    struct Lane {
        BatchVertexCopies* queue = nullptr;
        bool measure = false;
        uint64_t written = 0, eligible = 0, drained = 0;
        uint64_t indices = 0, narrow = 0, quads = 0;
    };
    // One owner-written record per ExecuteCommandLists, in FILETIME units for matching DXGI.
    // Shader and attachment tags sample the middle draw. A batch may contain other materials.
    struct Submission {
        uint64_t frame, window, ordinal, draws;
        uint64_t begin, prepared, recorded, ready, submitted;
        uint64_t vertices, peak, indices, narrow, quads;
        uint64_t vs, ps, color, depth, surface, tile;
    };
    static_assert(sizeof(Submission) == 20 * sizeof(uint64_t));
    struct Totals {
        uint64_t draws = 0, written = 0, eligible = 0, drained = 0;
        uint64_t peak_bytes = 0, recut_groups = 0, ahead_groups = 0;
        double record_ms = 0, ahead_ms = 0;
        void Add(const Totals& group) {
            draws += group.draws;
            written += group.written;
            eligible += group.eligible;
            drained += group.drained;
            peak_bytes += group.peak_bytes;
            recut_groups += group.recut_groups;
            record_ms += group.record_ms;
            ahead_groups += group.ahead_groups;
            ahead_ms += group.ahead_ms;
        }
    };

    // One reset between joined batches. No slot can be republished while a thief still holds it.
    void Reset() {
        used_.store(0, std::memory_order_relaxed);
        head_.store(0, std::memory_order_relaxed);
    }

    bool Offer(uint8_t* dst, const uint8_t* src, size_t bytes) {
        if (bytes < 2 * kPiece || bytes > kCapacity * kPiece ||
            used_.load(std::memory_order_relaxed) >= kCapacity) return false;
        const size_t lead = -uintptr_t(dst) & 63;
        const uint32_t count = uint32_t((bytes - lead) / kPiece);
        const uint32_t first = used_.fetch_add(count, std::memory_order_relaxed);
        if (first > kCapacity - count) return false;

        // Keep both partial cache lines on the owner. Only whole lines cross workers.
        size_t pos = lead;
        for (uint32_t i = 0; i < count; ++i, pos += kPiece)
            pieces_[first + i] = {dst + pos, src + pos, first + i};
        uint32_t head = head_.load(std::memory_order_relaxed);
        do {
            pieces_[first].next = head;
        } while (!head_.compare_exchange_weak(head, first + count, std::memory_order_release,
                                              std::memory_order_relaxed));
        if (lead) std::memcpy(dst, src, lead);
        if (pos < bytes) std::memcpy(dst + pos, src + pos, bytes - pos);
        return true;
    }

    // Every publisher drains after its final offer. No worker waits for a worker yet to start.
    uint64_t Drain() {
        uint64_t bytes = 0;
        uint32_t head = head_.load(std::memory_order_acquire);
        while (head) {
            const auto& piece = pieces_[head - 1];
            if (head_.compare_exchange_weak(head, piece.next, std::memory_order_acquire,
                                            std::memory_order_acquire)) {
                std::memcpy(piece.dst, piece.src, kPiece);
                bytes += kPiece;
            }
        }
        // Even an empty drain may have published the partial lines of an upload.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return bytes;
    }
};

}  // namespace gpu
