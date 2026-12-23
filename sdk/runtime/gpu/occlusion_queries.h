#pragma once
#include <algorithm>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "gpu/backend.h"

namespace gpu {

// Logical query generations share each draw's two hardware counters. A physical pair remains occupied until its
// readback fence has passed, even when every subscriber has begun another generation or rejected the draw state.
class OcclusionQueries {
public:
    static constexpr uint32_t kNoSlot = UINT32_MAX;

    explicit OcclusionQueries(uint32_t pairs) : slots_(pairs) {
        for (uint32_t i = pairs; i; --i) free_.push_back(i - 1);
    }

    void Begin(uint32_t id) {
        Logical& q = queries_[id];
        if (!q.open) active_.push_back(id);
        q = {};
        q.generation = ++generation_;
        q.open = true;
    }

    void End(uint32_t id) {
        auto it = queries_.find(id);
        if (it == queries_.end()) {
            queries_[id].status = QueryStatus::Failed;
            return;
        }
        Logical& q = it->second;
        if (!q.open) return;
        q.open = false;
        active_.erase(std::find(active_.begin(), active_.end(), id));
        Finish(q);
    }

    bool Open() const { return !active_.empty(); }
    bool Measuring() const {
        for (uint32_t id : active_) {
            if (queries_.at(id).status == QueryStatus::Pending) return true;
        }
        return false;
    }
    uint32_t Capacity() const { return uint32_t(slots_.size()); }
    uint32_t Available() const { return uint32_t(free_.size()); }
    uint64_t Fence(uint32_t slot) const { return slots_.at(slot).fence; }
    uint64_t LastFence(uint32_t id) const {
        auto it = queries_.find(id);
        return it == queries_.end() ? 0 : it->second.fence;
    }

    bool RejectActive(QueryStatus status) {
        bool changed = false;
        for (uint32_t id : active_) {
            Logical& q = queries_.at(id);
            if (q.status == QueryStatus::Pending) {
                q.status = status;
                changed = true;
            }
        }
        return changed;
    }

    void FailPending() {
        for (auto& [id, q] : queries_) {
            if (q.status == QueryStatus::Pending) q.status = QueryStatus::Failed;
        }
    }

    uint32_t Record(uint64_t fence) {
        if (!fence || free_.empty() || !Measuring()) return kNoSlot;
        uint32_t index = free_.back();
        free_.pop_back();
        Slot& slot = slots_[index];
        slot.fence = fence;
        for (uint32_t id : active_) {
            Logical& q = queries_.at(id);
            if (q.status != QueryStatus::Pending) continue;
            slot.subscribers.push_back({id, q.generation});
            q.pending++;
            q.fence = fence;
        }
        return index;
    }

    // Readback values are 64 bit. Title counters accumulate modulo 2^32, but pass > total is a broken measurement.
    bool Retire(uint32_t index, uint64_t completed, uint64_t total, uint64_t pass) {
        Slot& slot = slots_.at(index);
        if (!slot.fence || slot.fence > completed) return false;
        for (const Subscription& sub : slot.subscribers) {
            Logical& q = queries_.at(sub.id);
            if (q.generation != sub.generation) continue;
            q.pending--;
            if (q.status == QueryStatus::Pending) {
                if (pass > total) {
                    q.status = QueryStatus::Failed;
                } else {
                    q.counts.zpass += uint32_t(pass);
                    q.counts.zfail += uint32_t(total - pass);
                    q.counts.total += uint32_t(total);
                }
            }
            Finish(q);
        }
        slot.fence = 0;
        slot.subscribers.clear();
        free_.push_back(index);
        return true;
    }

    QueryStatus Result(uint32_t id, QueryCounts& counts) const {
        auto it = queries_.find(id);
        if (it == queries_.end()) return QueryStatus::Failed;
        if (it->second.status == QueryStatus::Ready) counts = it->second.counts;
        return it->second.status;
    }

private:
    struct Logical {
        uint64_t generation = 0;
        uint64_t fence = 0;
        QueryCounts counts;
        uint32_t pending = 0;
        bool open = false;
        QueryStatus status = QueryStatus::Pending;
    };
    struct Subscription {
        uint32_t id;
        uint64_t generation;
    };
    struct Slot {
        uint64_t fence = 0;
        std::vector<Subscription> subscribers;
    };
    static void Finish(Logical& q) {
        if (!q.open && !q.pending && q.status == QueryStatus::Pending) q.status = QueryStatus::Ready;
    }
    uint64_t generation_ = 0;
    std::unordered_map<uint32_t, Logical> queries_;
    std::vector<uint32_t> active_;
    std::vector<Slot> slots_;
    std::vector<uint32_t> free_;
};

}  // namespace gpu
