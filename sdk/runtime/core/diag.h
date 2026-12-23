#pragma once
#include <atomic>
#include <cstdlib>
#include <cstdint>
#include <filesystem>

// Diagnostics switched on by environment variables, read once.
namespace diag {

// The launcher enables diagnostic output for one game process only.
inline bool Enabled() {
    static const bool on = [] {
        const char* value = std::getenv("XEX_DIAGNOSTICS");
        return value && value[0] == '1' && !value[1];
    }();
    return on;
}

// F3 rearms bounded audio diagnostics when XEX_AUDIO_TRACE is enabled.
inline std::atomic<bool> g_audio_trace_request{false};

// F3, the switches below and a title's own debug features
#ifdef NDEBUG
inline constexpr bool kDebug = false;
#else
inline constexpr bool kDebug = true;
#endif

// XEX_PERF set: opt-in perf log lines once a second, including release builds.
inline bool Perf() {
    static const bool on = std::getenv("XEX_PERF") != nullptr;
    return on;
}

// Guest/UI/render threads contribute only under XEX_PERF; the renderer drains once per log window.
// Separate relaxed counters may straddle a window boundary; they never synchronize game execution.
struct WaitCounter {
    std::atomic<uint64_t> ns{0}, calls{0}, requested_ns{0}, late_ns{0};
    void Add(uint64_t elapsed, uint64_t requested = 0, uint64_t late = 0) {
        ns.fetch_add(elapsed, std::memory_order_relaxed);
        requested_ns.fetch_add(requested, std::memory_order_relaxed);
        late_ns.fetch_add(late, std::memory_order_relaxed);
        calls.fetch_add(1, std::memory_order_relaxed);
    }
};
inline WaitCounter host_pace, native_delay, present_queue, dxgi_present, frame_fence;
inline std::atomic<uint32_t> pace_cap{0};
// A title may identify a specific native sleep by leaf/caller return addresses and saved-LR slot.
// Publish the slot before the packed returns; zero leaves native attribution disabled.
inline std::atomic<uint64_t> native_delay_returns{0};
inline std::atomic<uint32_t> native_delay_stack_offset{0};

// XEX_CAPTURE_DIR: where F3 saves a frame, empty: a captures folder beside the exe
inline const std::filesystem::path& CaptureDir() {
    static const std::filesystem::path dir = [] {
#ifdef _WIN32
        const wchar_t* v = _wgetenv(L"XEX_CAPTURE_DIR");
#else
        const char* v = std::getenv("XEX_CAPTURE_DIR");
#endif
        return v ? std::filesystem::path(v) : std::filesystem::path();
    }();
    return dir;
}

}  // namespace diag
