// The guest's clocks: the time base, the interrupt time and the tick count run from one steady count, which a focus
// pause holds still
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>

#include "kernel/kernel.h"

namespace kernel {

namespace {

std::atomic<uint32_t> g_version{0};  // odd while a hold starts or ends
std::atomic<int64_t> g_held_at{-1};  // the guest time a hold stopped at, -1 running
std::atomic<int64_t> g_held_total{0};
std::mutex g_hold_lock;

int64_t SteadyNs() {
    using namespace std::chrono;
    static const auto start = steady_clock::now();
    return duration_cast<nanoseconds>(steady_clock::now() - start).count();
}

int64_t RunningNs(int64_t now, int64_t held_total) {
    // A checkpoint from another process can be ahead of this process's steady clock.
    constexpr auto max = std::numeric_limits<int64_t>::max();
    return held_total < 0 && now > max + held_total ? max : now - held_total;
}

}  // namespace

int64_t GuestNs() {
    for (;;) {
        uint32_t version = g_version;
        int64_t held = g_held_at;
        int64_t ns = held >= 0 ? held : RunningNs(SteadyNs(), g_held_total);
        if (!(version & 1) && version == g_version) return ns;
    }
}

void HoldGuestTime(bool held) {
    std::lock_guard lock(g_hold_lock);
    if (held == (g_held_at >= 0)) return;
    g_version++;
    int64_t now = SteadyNs();
    if (held) {
        g_held_at = RunningNs(now, g_held_total);
    } else {
        g_held_total = now - g_held_at;
        g_held_at = -1;
    }
    g_version++;
}

bool ReadHeldGuestTime(int64_t& nanoseconds) {
    std::lock_guard lock(g_hold_lock);
    const int64_t held = g_held_at;
    if (held < 0) return false;
    nanoseconds = held;
    return true;
}

bool RestoreHeldGuestTime(int64_t nanoseconds) {
    std::lock_guard lock(g_hold_lock);
    if (nanoseconds < 0 || g_held_at < 0) return false;
    g_version++;
    g_held_at = nanoseconds;
    g_version++;
    return true;
}

}  // namespace kernel
