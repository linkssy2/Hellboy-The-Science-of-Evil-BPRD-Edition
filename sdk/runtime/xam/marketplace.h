#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace xam {

// An optional, title-owned list of known packages. Configure before InstallContent.
// The list and its strings must outlive the title. Unlisted packages have no rights.
struct MarketplaceSource {
    const char* file;
    size_t bytes;
    const char* sha1;
    void (*on_verified)(const std::string& folder) = nullptr;
};
void ConfigureMarketplace(std::span<const MarketplaceSource> sources, bool enabled);
std::vector<std::string> InstalledContentNames();

// Call only on the verified source bytes. Ignore every account, console and
// flagged record. A cache folder or the file name cannot establish a license.
inline uint32_t GlobalLicenseMask(std::span<const uint8_t> data) {
    constexpr size_t start = 0x22C, end = 0x32C;
    if (data.size() < end || data[0] != 'L' || data[1] != 'I' || data[2] != 'V' || data[3] != 'E') return 0;
    auto word = [&](size_t i) {
        return uint32_t(data[i]) << 24 | uint32_t(data[i + 1]) << 16 | uint32_t(data[i + 2]) << 8 | data[i + 3];
    };
    uint32_t mask = 0;
    for (size_t i = start; i < end; i += 16)
        if (word(i) == UINT32_MAX && word(i + 4) == UINT32_MAX && !word(i + 12)) mask |= word(i + 8);
    return mask;
}

}  // namespace xam
