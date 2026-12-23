#pragma once
#include <array>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <utility>

namespace gpu {

// Pipeline publication releases the drawing lanes immediately. Keep a strong
// reference to each PSO and private copies of both shaders until storage finishes.
template<class Pipeline>
class PipelineCacheWriter {
    static constexpr size_t kMaxBytes = 256 * 1024;
    struct Entry {
        Pipeline pipeline{};
        std::unique_ptr<uint8_t[]> bytes;
    };
    std::array<Entry, 64> queue_{};
    size_t head_ = 0, count_ = 0;
    bool stopping_ = false;
    std::mutex lock_;
    std::condition_variable ready_;
    std::thread worker_;

public:
    explicit PipelineCacheWriter(std::function<void(const Pipeline&)> store)
        : worker_([this, store = std::move(store)] {
            for (;;) {
                Entry entry;
                {
                    std::unique_lock lock(lock_);
                    ready_.wait(lock, [&] { return stopping_ || count_; });
                    if (!count_) return;
                    entry = std::move(queue_[head_]);
                    head_ = (head_ + 1) % queue_.size();
                    --count_;
                }
                store(entry.pipeline);
            }
        }) {}

    ~PipelineCacheWriter() {
        {
            std::lock_guard lock(lock_);
            stopping_ = true;
        }
        ready_.notify_one();
        worker_.join();
    }

    // Keep the synchronous path for oversized records, allocation failure or a full queue.
    bool TryQueue(const Pipeline& b) {
        const size_t vs = b.vs.BytecodeLength, ps = b.ps.BytecodeLength;
        if (!b.pso || !vs || !b.vs.pShaderBytecode || (ps && !b.ps.pShaderBytecode) ||
            vs > kMaxBytes || ps > kMaxBytes - vs) return false;
        std::unique_ptr<uint8_t[]> bytes(new (std::nothrow) uint8_t[vs + ps]);
        if (!bytes) return false;
        std::memcpy(bytes.get(), b.vs.pShaderBytecode, vs);
        if (ps) std::memcpy(bytes.get() + vs, b.ps.pShaderBytecode, ps);
        {
            std::lock_guard lock(lock_);
            if (stopping_ || count_ == queue_.size()) return false;
            auto& entry = queue_[(head_ + count_) % queue_.size()];
            entry.bytes = std::move(bytes);
            entry.pipeline = b;
            entry.pipeline.vs.pShaderBytecode = entry.bytes.get();
            entry.pipeline.ps.pShaderBytecode = ps ? entry.bytes.get() + vs : nullptr;
            ++count_;
        }
        ready_.notify_one();
        return true;
    }
};

} // namespace gpu
