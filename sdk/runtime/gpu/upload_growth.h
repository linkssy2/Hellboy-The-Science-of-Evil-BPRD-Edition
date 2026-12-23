#pragma once

#include <algorithm>
#include <cstdint>

namespace gpu {

// One writer per upload ring. The render thread drains it after recording jobs join.
struct UploadGrowth {
    uint64_t count = 0, bytes = 0, total_ns = 0, longest_ns = 0;

    void Record(uint64_t allocated, uint64_t elapsed_ns) {
        ++count;
        bytes += allocated;
        total_ns += elapsed_ns;
        longest_ns = std::max(longest_ns, elapsed_ns);
    }

    void DrainInto(UploadGrowth& frame) {
        frame.count += count;
        frame.bytes += bytes;
        frame.total_ns += total_ns;
        frame.longest_ns = std::max(frame.longest_ns, longest_ns);
        *this = {};
    }
};

}  // namespace gpu
