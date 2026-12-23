#pragma once
#include "core/log.h"
#include "gpu/capture_span_cache.h"
#include "kernel/memory.h"
#include <chrono>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <windows.h>

namespace gpu {

// Only the guest producer touches this state. Change modes between whole
// presents so a recorded parent never combines two watch policies.
class GeometryCompare {
    using Clock = std::chrono::steady_clock;
    static constexpr unsigned kVerify = 3, kGroup = 5, kEnd = kVerify + 10 * kGroup;
    HANDLE request_ = nullptr;
    HANDLE bypass_static_ = nullptr;
    bool static_on_ = false, static_stats_ = false;
    unsigned static_frames_ = 0;
    CaptureWriteWatch watch_{mem::SnapshotEpoch, mem::SnapshotSpanUnchanged};
    Clock::time_point since_{};
    uint64_t armed_ = 0, faults_ = 0;
    unsigned window_ = 0, frames_ = 0;
    bool running_ = false, active_ = false, validated_ = false;
    bool options_ = false, early_ = false;

    void SetMode(CaptureSpanCache& cache, bool active) {
        active_ = active;
        watch_.verify_all = window_ < kVerify;
        cache.SetWriteWatch(active ? &watch_ : nullptr);
    }
    void BeginWindow(CaptureSpanCache& cache, Clock::time_point now) {
        since_ = now;
        frames_ = 0;
        watch_.exact = watch_.contained = watch_.skipped = watch_.verified = 0;
        armed_ = mem::SnapshotArmedPages();
        faults_ = mem::SnapshotFaults();
        cache.ResetWindow();
        SetMode(cache, window_ < kVerify || (window_ - kVerify) / kGroup % 2 == 0);
    }
    // Alternate each addition against the measured write-watch baseline.
    // The two experiments never overlap and neither survives the last window.
    void Options(CaptureSpanCache& cache) {
        if (!running_) {
            if (WaitForSingleObject(request_, 0) != WAIT_OBJECT_0) return;
            LOGR("Geometry options begin pid=%lu", GetCurrentProcessId());
            running_ = true;
            window_ = 0;
        } else {
            ++frames_;
            if (Clock::now() - since_ < std::chrono::seconds(2)) return;
            const auto& t = cache.totals;
            const auto* sub = cache.ContainmentStats();
            LOGR("Geometry options window=%u mode=%s frames=%u work=%llu skipped=%llu extra_exact=%llu "
                 "extra_contained=%llu mismatches=%llu copied=%llu draws=%llu limited=%llu",
                 window_, early_ ? "early" : watch_.allow_proven_overflow ? "budget" : "baseline",
                 frames_, t.work_bytes, watch_.skipped, watch_.extra_exact, watch_.extra_contained,
                 watch_.mismatches, t.copied_bytes, t.segmented_draws,
                 t.budget_denied_bytes + (sub ? sub->budget_bytes : 0));
            if (++window_ == 16) {
                early_ = watch_.allow_proven_overflow = running_ = false;
                LOGR("Geometry options end windows=%u mismatches=%llu", window_, watch_.mismatches);
                return;
            }
        }
        early_ = window_ % 8 == 3 || window_ % 8 == 6;
        watch_.allow_proven_overflow = window_ % 8 == 1 || window_ % 8 == 4;
        watch_.skipped = watch_.extra_exact = watch_.extra_contained = 0;
        frames_ = 0;
        cache.ResetWindow();
        since_ = Clock::now();
    }

public:
    ~GeometryCompare() {
        if (request_) CloseHandle(request_);
        if (bypass_static_) CloseHandle(bypass_static_);
    }
    // The timed trial owns its own switches. Normal play needs no event,
    // timing windows, counter resets or periodic logging.
    void Configure(CaptureSpanCache& cache, bool enable, bool city = false) {
        if (request_) return;
        const char* setting = std::getenv("XEX_SNAPSHOT_WATCH");
        enable = enable && !watch_.mismatches && (!setting || !*setting || std::strcmp(setting, "1") == 0);
        if (active_ == enable) return;
        active_ = enable;
        watch_.arm_pages = 128;
        watch_.verify_all = false;
        const char* overflow = std::getenv("XEX_SNAPSHOT_OVERFLOW");
        watch_.allow_proven_overflow = enable && (!overflow || !*overflow || std::strcmp(overflow, "1") == 0);
        cache.SetWriteWatch(enable ? &watch_ : nullptr);
        const char* mesh = std::getenv("XEX_STATIC_MESH");
        const bool compare = mesh && !std::strcmp(mesh, "compare");
        if (enable && compare && !bypass_static_) {
            wchar_t name[96];
            swprintf_s(name, L"Local\\XEXRecomp.StaticMeshBypass.%lu", GetCurrentProcessId());
            bypass_static_ = CreateEventW(nullptr, TRUE, FALSE, name);
        }
        static_on_ = enable && (mesh && *mesh ? !std::strcmp(mesh, "1") || (compare && bypass_static_) : city);
        const char* stats = std::getenv("XEX_STATIC_MESH_STATS");
        static_stats_ = static_on_ && stats && !std::strcmp(stats, "1");
        cache.SetStaticMeshes(static_on_);
        if (static_on_) LOGR("Static meshes enabled comparison=%u", unsigned(compare));
        LOGR("Geometry write tracking: active=%u certified_overflow=%u",
             unsigned(enable), unsigned(watch_.allow_proven_overflow));
    }
    void Arm() {
        wchar_t name[96];
        swprintf_s(name, L"Local\\XEXRecomp.GeometryCompare.%lu", GetCurrentProcessId());
        request_ = CreateEventW(nullptr, FALSE, FALSE, name);
        if (request_) LOGR("Geometry %s armed pid=%lu", options_ ? "options" : "compare", GetCurrentProcessId());
    }
    void ArmOptions() {
        if (!request_ && active_) {
            options_ = true;
            Arm();
            if (request_) watch_.allow_proven_overflow = false;
            else options_ = false;
        }
    }
    bool Early() const { return early_; }
    void Present(CaptureSpanCache& cache, bool supported, bool mapped_city = false) {
        if (!request_ && !active_) return;
        if (!supported || watch_.mismatches) {
            SetMode(cache, false);
            early_ = options_ = running_ = watch_.allow_proven_overflow = false;
            LOGR("Geometry compare stopped supported=%u mismatches=%llu", unsigned(supported), watch_.mismatches);
            if (request_) CloseHandle(request_);
            request_ = nullptr;
            return;
        }
        // Bound protection work even in the first frame after a large streaming change.
        watch_.arm_pages = mapped_city && static_on_ && !request_ ? 1024 : 128;
        if (bypass_static_ || static_stats_) {
            const bool next = !bypass_static_ || WaitForSingleObject(bypass_static_, 0) == WAIT_TIMEOUT;
            if (++static_frames_ == 300 || static_on_ != next) {
                const auto& m = cache.meshes;
                LOGR("Static meshes mode=%u frames=%u hits=%llu saved=%llu inserted=%llu audited=%llu "
                     "unprotected=%llu full=%llu copied=%llu mismatches=%llu next=%u "
                     "transferred=%llu denied=%llu arena_denials=%llu armed_total=%llu faults_total=%llu",
                     unsigned(static_on_), static_frames_, m.hits, m.saved, m.inserted, m.audited, m.rejected,
                     m.full, cache.totals.copied_bytes, watch_.mismatches, unsigned(next),
                     cache.totals.transferred_bytes, cache.totals.budget_denied_bytes, cache.totals.arena_denials,
                     mem::SnapshotArmedPages(), mem::SnapshotFaults());
                static_frames_ = 0;
                cache.meshes = {};
                cache.ResetWindow();
                static_on_ = next;
                cache.SetStaticMeshes(next);
            }
        }
        if (!request_) return;
        if (options_) return Options(cache);
        if (!running_) {
            if (WaitForSingleObject(request_, 0) != WAIT_OBJECT_0) return;
            if (window_ == kEnd) {
                if (validated_) SetMode(cache, !active_);
                LOGR("Geometry compare fixed active=%u", unsigned(active_));
                return;
            }
            running_ = true;
            BeginWindow(cache, Clock::now());
            LOGR("Geometry compare begin pid=%lu", GetCurrentProcessId());
            return;
        }
        ++frames_;
        const auto now = Clock::now();
        if (now - since_ < std::chrono::seconds(1)) return;
        const auto& t = cache.totals;
        const char* mode = watch_.verify_all ? "shadow" : (active_ ? "on" : "off");
        LOGR("Geometry compare window=%u mode=%s frames=%u work=%llu exact=%llu contained=%llu "
             "verified=%llu skipped=%llu mismatches=%llu copied=%llu draws=%llu armed_pages=%llu faults=%llu",
             window_, mode, frames_, t.work_bytes, watch_.exact, watch_.contained, watch_.verified, watch_.skipped,
             watch_.mismatches, t.copied_bytes, t.segmented_draws,
             mem::SnapshotArmedPages() - armed_, mem::SnapshotFaults() - faults_);
        if (watch_.verify_all && watch_.verified) validated_ = true;
        ++window_;
        if (window_ == kEnd || (window_ == kVerify && !validated_)) {
            SetMode(cache, false);
            running_ = false;
            LOGR("Geometry compare end windows=%u mismatches=%llu", window_, watch_.mismatches);
            if (!validated_) {
                CloseHandle(request_);
                request_ = nullptr;
            }
        } else {
            BeginWindow(cache, now);
        }
    }
};
} // namespace gpu
#endif
