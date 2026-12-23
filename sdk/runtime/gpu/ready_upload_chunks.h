#pragma once
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace gpu {

// Only newly created, never submitted resources enter this queue. The recording
// lane takes ownership permanently. Fences and recycling remain the lane's job.
template<class Chunk>
class ReadyUploadChunks {
public:
    static constexpr size_t kCapacity = 4;
    static constexpr size_t kMaxCapacity = 12;
    struct Counters { uint64_t hits, misses, contended; };

    explicit ReadyUploadChunks(std::function<std::optional<Chunk>()> create, size_t requested_capacity = kCapacity)
        : capacity_(std::clamp(requested_capacity, size_t{1}, kMaxCapacity)),
          worker_([this, create = std::move(create)] { Fill(create); }) {}
    size_t Capacity() const noexcept { return capacity_; }
    ~ReadyUploadChunks() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        changed_.notify_one();
        worker_.join();
    }

    std::optional<Chunk> TryTake() {
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock) {
            contended_.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        if (!count_) {
            empty_.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
        Chunk chunk = std::move(ready_[--count_]);
        hits_.fetch_add(1, std::memory_order_relaxed);
        lock.unlock();
        changed_.notify_one();
        return chunk;
    }

    Counters TakeCounters() noexcept {
        const auto contended = contended_.exchange(0, std::memory_order_relaxed);
        const auto empty = empty_.exchange(0, std::memory_order_relaxed);
        return {hits_.exchange(0, std::memory_order_relaxed), empty + contended, contended};
    }

private:
    void Fill(const std::function<std::optional<Chunk>()>& create) {
        std::unique_lock lock(mutex_);
        for (;;) {
            changed_.wait(lock, [&] { return stopping_ || count_ < capacity_; });
            if (stopping_) return;
            lock.unlock();
            std::optional<Chunk> chunk;
            try { chunk = create(); }
            catch (...) { chunk.reset(); }
            lock.lock();
            if (stopping_) return;
            if (!chunk) {
                // Relieve allocation pressure. Resource destruction can enter the driver, so do it unlocked.
                auto released = std::move(ready_);
                count_ = 0;
                lock.unlock();
                return;
            }
            ready_[count_++] = std::move(*chunk);
        }
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    const size_t capacity_;
    std::array<Chunk, kMaxCapacity> ready_{};
    size_t count_ = 0;
    bool stopping_ = false;
    std::atomic<uint64_t> hits_{0}, empty_{0}, contended_{0};
    std::thread worker_;
};

} // namespace gpu
