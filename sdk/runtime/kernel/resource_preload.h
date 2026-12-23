#pragma once
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <stop_token>

#include "kernel/disc.h"

namespace kernel::preload {

// Optional title preparation after mounts are live and before guest threads.
inline void (*on_mounted)(uint64_t available) = nullptr;

constexpr uint64_t kMiB = 1024 * 1024;
constexpr size_t kScratchSize = kMiB;
constexpr uint64_t kReserve = 512 * kMiB;

// Leave memory for the game and renderer. File cache remains reclaimable by the OS.
constexpr uint64_t Budget(uint64_t available) {
    return available <= kReserve ? 0 : std::min<uint64_t>(640 * kMiB, (available - kReserve) / 8);
}

enum class Status { Complete, Unavailable, Limited, Stopped };
struct Result { uint64_t bytes = 0; Status status = Status::Unavailable; };

// Read from an independent stream or use positioned disc reads. The guest's file handle never moves.
template<class CanRead>
Result ReadTarget(const std::filesystem::path& host, const Disc* disc, const Disc::Entry* entry,
                  std::span<uint8_t> scratch, uint64_t budget, CanRead can_read) {
    if (scratch.empty() || !budget || !can_read()) return {0, Status::Stopped};
    std::ifstream file;
    uint64_t size;
    if (disc) {
        if (!entry || entry->dir) return {};
        size = entry->size;
    } else {
        std::error_code ec;
        if (host.empty() || !std::filesystem::is_regular_file(host, ec)) return {};
        file.open(host, std::ios::binary | std::ios::ate);
        const auto end = file.tellg();
        if (end < 0 || !file.seekg(0)) return {};
        size = uint64_t(end);
    }
    uint64_t done = 0;
    const uint64_t limit = std::min(size, budget);
    while (done < limit) {
        if (!can_read()) return {done, Status::Stopped};
        const auto count = uint32_t(std::min({limit - done, uint64_t(scratch.size()), uint64_t(kScratchSize)}));
        uint32_t got;
        if (disc) got = disc->Read(*entry, done, scratch.data(), count);
        else {
            file.read(reinterpret_cast<char*>(scratch.data()), count);
            got = uint32_t(file.gcount());
        }
        done += got;
        if (got != count) return {done, Status::Unavailable};
    }
    return {done, done == size ? Status::Complete : Status::Limited};
}

Result ReadGameAsset(const char* name, std::span<uint8_t> scratch, uint64_t budget,
                     std::stop_token stop, bool (*memory_ok)());

}  // namespace kernel::preload
