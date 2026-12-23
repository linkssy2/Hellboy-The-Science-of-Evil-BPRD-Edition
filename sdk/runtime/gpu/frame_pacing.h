#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace gpu {

// Diagnostic backend frame-completion intervals, not GPU execution or display scanout times.
// Storage is bounded and recording never allocates or performs I/O. Reporting sorts
// once per log window and retains the previous timestamp across window boundaries.
class FramePacing {
public:
    static constexpr size_t kCapacity = 4096;
    struct Report {
        size_t samples = 0, dropped = 0, invalid = 0;
        uint64_t p50 = 0, p95 = 0, p99 = 0, maximum = 0;
        size_t overGoal = 0, over60 = 0, over30 = 0, over50ms = 0;
    };

    void Observe(int64_t now_ns) noexcept {
        if (now_ns < 0 || (have_previous_ && now_ns <= previous_)) {
            ++invalid_;
            have_previous_ = false;
            return;
        }
        if (have_previous_) {
            const uint64_t interval = uint64_t(now_ns - previous_);
            if (count_ < intervals_.size()) intervals_[count_++] = interval;
            else ++dropped_;
        }
        previous_ = now_ns;
        have_previous_ = true;
    }

    Report TakeReport() noexcept {
        Report report;
        report.samples = count_;
        report.dropped = dropped_;
        report.invalid = invalid_;
        std::sort(intervals_.begin(), intervals_.begin() + count_);
        if (count_) {
            // Nearest-rank percentiles; no interpolation or hidden missing samples.
            report.p50 = intervals_[(count_ * 50 + 99) / 100 - 1];
            report.p95 = intervals_[(count_ * 95 + 99) / 100 - 1];
            report.p99 = intervals_[(count_ * 99 + 99) / 100 - 1];
            report.maximum = intervals_[count_ - 1];
            for (size_t i = 0; i < count_; ++i) {
                report.overGoal += intervals_[i] > 10351967;  // 96.6 FPS, rounded to one nanosecond.
                report.over60 += intervals_[i] > 16666667;
                report.over30 += intervals_[i] > 33333333;
                report.over50ms += intervals_[i] > 50000000;
            }
        }
        count_ = dropped_ = invalid_ = 0;
        return report;
    }

private:
    std::array<uint64_t, kCapacity> intervals_{};
    size_t count_ = 0, dropped_ = 0, invalid_ = 0;
    int64_t previous_ = 0;
    bool have_previous_ = false;
};

}  // namespace gpu
