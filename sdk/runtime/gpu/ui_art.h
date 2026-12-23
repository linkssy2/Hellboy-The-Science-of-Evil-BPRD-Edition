#pragma once
#include "gpu/texturedumper.h"
#include <atomic>
#include <memory>
#include <new>
#include <utility>

namespace gpu {
// A CPU-only request. Jobs own their input across game writes, render resets and
// texture-pack changes. GPU resources are only created by the render thread.
struct UiArt {
    using Image = texturedumper::Image;
    using Convert = bool (*)(const Image&, Image&);
    uint64_t key = 0;
    Image result;
    std::atomic<bool> ready{false};

    template<class Submit>
    static void Queue(std::shared_ptr<UiArt>& slot, uint64_t key, Image input, Convert convert, Submit submit) {
        slot = std::make_shared<UiArt>();
        slot->key = key;
        submit([weak=std::weak_ptr<UiArt>(slot), input=std::move(input), convert] {
            auto job = weak.lock();
            if (!job) return;
            try {
                if (!convert(input, job->result)) job->result = {};
            } catch (const std::bad_alloc&) {
                job->result = {};
            }
            job->ready.store(true,std::memory_order_release);
        });
    }
    static std::shared_ptr<UiArt> Take(std::shared_ptr<UiArt>& slot) {
        if (!slot || !slot->ready.load(std::memory_order_acquire)) return {};
        return std::exchange(slot, {});
    }
};
}
