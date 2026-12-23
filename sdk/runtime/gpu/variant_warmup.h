#pragma once
#include "gpu/shaders.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <new>
#ifdef _WIN32
#include <io.h>
#include <share.h>
#endif
#include <type_traits>
#include <unordered_map>

namespace gpu {

// Only draw options are persisted. Translation always uses the live shader and current translator.
// The filename versions the option layout. Each packed record carries its own integrity check.
class VariantWarmup {
public:
    VariantWarmup() = default;
    VariantWarmup(const VariantWarmup&) = delete;
    ~VariantWarmup() { if (file_) std::fclose(file_); }

#ifdef _WIN32
    void Open(const std::filesystem::path& path) {
        if (file_) return;
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        file_ = _wfsopen(path.c_str(), L"a+b", _SH_DENYWR);
        const bool can_append = file_ != nullptr;
        if (!file_) file_ = _wfsopen(path.c_str(), L"rb", _SH_DENYNO);
        if (!file_) return;
        std::rewind(file_);
        Record record{};
        size_t valid = 0, read = 0;
        while (valid < kMaxRecords && (read = std::fread(record.data(), 1, record.size(), file_)) == record.size()) {
            if (!Load(record)) break;
            ++valid;
        }
        // Keep earlier complete records after a short write. A second running instance only reads.
        writable_ = can_append && valid < kMaxRecords && !std::ferror(file_);
        records_on_disk_ = valid;
        if (writable_ && read && _chsize_s(_fileno(file_), valid * record.size())) writable_ = false;
        if (writable_ && _fseeki64(file_, 0, SEEK_END)) writable_ = false;
    }
#endif
    size_t Count() const { return count_; }
    // Startup hints share exact-match lookup with learned entries but never write the player's file.
    void Seed(uint64_t code, ShaderStage stage, uint32_t words, const ShaderOptions& opt) {
        if (words) Add(code, stage, words, opt);
    }
    bool PendingWrite() const { return dirty_.load(std::memory_order_relaxed); }
    // Called under the renderer lock, like Observe. Do not issue I/O during idle frames.
    bool Flush() {
        if (!dirty_.exchange(false, std::memory_order_relaxed)) return false;
        if (!std::fflush(file_)) return true;
        writable_ = false;
        return false;
    }

    template <class Visit>
    void ForShader(uint64_t code, ShaderStage stage, size_t words, Visit&& visit) const {
        auto it = known_.find(code);
        if (it != known_.end()) for (const Recipe& r : it->second)
            if (r.stage == stage && r.words == words) visit(r.options);
    }

    void Observe(uint64_t code, ShaderStage stage, size_t words, const ShaderOptions& opt) {
        if (!writable_ || records_on_disk_ >= kMaxRecords || !words || words > UINT32_MAX) return;
        try {
            if (!Add(code, stage, uint32_t(words), opt)) return;
        } catch (const std::bad_alloc&) {
            writable_ = false;
            return;
        }
        Record record{};
        uint32_t size = uint32_t(words);
        std::memcpy(record.data() + 8, &code, sizeof(code));
        std::memcpy(record.data() + 16, &size, sizeof(size));
        record[20] = uint8_t(stage);
        std::memcpy(record.data() + 21, &opt, sizeof(opt));
        uint64_t check = Checksum(record);
        std::memcpy(record.data(), &check, sizeof(check));
        // Batch writes under the renderer lock. An abrupt exit can lose the most recent observations.
        ++records_on_disk_;
        if (std::fwrite(record.data(), 1, record.size(), file_) != record.size()) {
            writable_ = false;
            return;
        }
        dirty_.store(true, std::memory_order_relaxed);
        if (records_on_disk_ == 1 || records_on_disk_ % 16 == 0) Flush();
    }

private:
    static_assert(sizeof(ShaderOptions) == 182 && std::has_unique_object_representations_v<ShaderOptions>,
                  "version the D3D12 variant recipe file when changing ShaderOptions");
    static constexpr size_t kMaxRecords = 16384, kMaxPerShader = 256;
    using Record = std::array<uint8_t, 21 + sizeof(ShaderOptions)>;
    struct Recipe { ShaderStage stage; uint32_t words; ShaderOptions options; };
    FILE* file_ = nullptr;
    std::atomic_bool dirty_{false};
    bool writable_ = false;
    size_t count_ = 0;
    size_t records_on_disk_ = 0;
    std::unordered_map<uint64_t, std::vector<Recipe>> known_;

    static uint64_t Checksum(const Record& record) {
        uint64_t value = 14695981039346656037ull;
        for (size_t i = 8; i < record.size(); ++i) value = (value ^ record[i]) * 1099511628211ull;
        return value;
    }
    bool Add(uint64_t code, ShaderStage stage, uint32_t words, const ShaderOptions& options) {
        if (count_ >= kMaxRecords) return false;
        auto& entries = known_[code];
        if (entries.size() >= kMaxPerShader) return false;
        for (const auto& e : entries)
            if (e.stage == stage && e.words == words && !std::memcmp(&e.options, &options, sizeof(options))) return false;
        entries.push_back({stage, words, options});
        ++count_;
        return true;
    }
    bool Load(const Record& r) {
        uint64_t check, code;
        uint32_t words;
        std::memcpy(&check, r.data(), 8); std::memcpy(&code, r.data()+8, 8); std::memcpy(&words, r.data()+16, 4);
        if (check != Checksum(r) || !words || r[20] > uint8_t(ShaderStage::Pixel)) return false;
        const uint8_t* bytes = r.data() + 21;
        auto bools = [&](size_t at, size_t n) { return std::all_of(bytes+at, bytes+at+n, [](uint8_t b){return b <= 1;}); };
        if (!bools(offsetof(ShaderOptions, alpha_test), 1) || !bools(offsetof(ShaderOptions, flat), 32) ||
            !bools(offsetof(ShaderOptions, stacked), 32) || !bools(offsetof(ShaderOptions, motion), 4)) return false;
        ShaderOptions options;
        std::memcpy(&options, bytes, sizeof(options));
        Add(code, ShaderStage(r[20]), words, options);
        return true;
    }
};

} // namespace gpu
