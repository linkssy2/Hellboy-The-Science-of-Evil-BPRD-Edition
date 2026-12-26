#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "xam/marketplace.h"
#include "xam/xam.h"
#include "xex/package.h"

namespace fs = std::filesystem;

namespace kernel {

using namespace xam;

namespace {

// Content packages are folders on the hard disk: Content\<XUID or 0>\<title>\<type>\<display name>, holding the
// display name, then the package's file name in kContentInfo, which the title never lists, so a folder copied whole
// is the whole package. Earlier builds named the folder by its file name, the display name in a .name file beside.
constexpr uint32_t kHardDisk = 1;
// XCONTENT_DATA: DeviceID, dwContentType, szDisplayName (128 wide characters), szFileName (42 characters)
constexpr uint32_t kContentDataSize = 0x134;
constexpr uint32_t kContentDevice = 0x0;
constexpr uint32_t kContentType = 0x4;
constexpr uint32_t kContentDisplayName = 0x8;
constexpr uint32_t kDisplayNameChars = 128;
constexpr uint32_t kContentFileName = 0x108;
constexpr uint32_t kFileNameChars = 42;
// XamContentCreateEx disposition in the low four bits of its flags, transfer flags such as 0x10 above,
// and what it reports
enum : uint32_t { kCreateNew = 1, kCreateAlways = 2, kOpenExisting = 3, kOpenAlways = 4, kTruncateExisting = 5 };
constexpr uint32_t kDispositionMask = 0xF;
constexpr uint32_t kCreated = 1;
constexpr uint32_t kOpened = 2;

std::string Hex(uint64_t v, int digits) {
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%0*llX", digits, (unsigned long long)v);
    return buf;
}

// the console path of a content type's folder for a user
std::string TypeFolder(uint32_t user, uint32_t type) {
    uint64_t owner = user == kUserIndexNone ? 0 : kOfflineXuid;
    return "\\Device\\Harddisk0\\Partition1\\Content\\" + Hex(owner, 16) + "\\" + Hex(LoadedImage().title_id, 8) +
           "\\" + Hex(type, 8);
}

std::string FileNameOf(uint32_t data) { return ReadCString(data + kContentFileName, kFileNameChars); }

bool ValidFileName(const std::string& name) {
    return !name.empty() && name != "." && name != ".." && name.find_first_of("\\/:\r\n") == std::string::npos;
}

std::string DisplayNameOf(uint32_t data) {
    std::string s;
    for (uint32_t i = 0; i < kDisplayNameChars; i++) {
        uint16_t c = R16(data + kContentDisplayName + i * 2);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    return s;
}

std::string PackagePath(uint32_t user, uint32_t data) {
    return TypeFolder(user, R32(data + kContentType)) + "\\" + FileNameOf(data);
}

struct Package {
    std::string display;
    std::string file;
};

// Populated once at boot, before the first guest thread. The cache is never
// itself authoritative for enumeration or license data.
struct InstalledPack {
    fs::path folder;
    std::string id;
    uint32_t mask;
    std::vector<uint8_t> thumbnail;
};
std::span<const MarketplaceSource> g_sources;
bool g_marketplace_enabled = false;
std::vector<InstalledPack> g_installed;

bool Managed(uint32_t type) { return type == xex::kMarketplaceContent && !g_sources.empty(); }

const InstalledPack* Installed(uint32_t data) {
    if (!data || !Managed(R32(data + kContentType))) return nullptr;
    std::string id = FileNameOf(data);
    for (const auto& pack : g_installed)
        if (pack.id == id) return &pack;
    return nullptr;
}

fs::path LegacyName(const fs::path& folder) { return folder.string() + ".name"; }

Package ReadPackage(const fs::path& folder, bool* current = nullptr) {
    Package p{{}, folder.filename().string()};
    std::error_code ec;
    const bool has_info = fs::exists(folder / kContentInfo, ec);
    std::ifstream name(has_info ? folder / kContentInfo : LegacyName(folder));
    std::getline(name, p.display);
    std::string file;
#ifdef _WIN32
    const bool complete = std::getline(name, file) && !file.empty();
#else
    // Windows text streams translate CRLF. Accept copied profiles on Linux too.
    std::getline(name, file);
    if (p.display.ends_with('\r')) p.display.pop_back();
    if (file.ends_with('\r')) file.pop_back();
    const bool complete = name && !file.empty();
#endif
    if (complete) p.file = file;
    if (current) *current = has_info && complete;
    return p;
}

// a display name as a folder name: what Windows refuses becomes '_', a name taken gets a number
fs::path FreeFolder(const fs::path& type, const std::string& display, const std::string& file) {
    std::string base;
    for (char c : display) base += uint8_t(c) < 32 || std::strchr("<>:\"/\\|?*", c) ? '_' : c;
    while (!base.empty() && (base.back() == '.' || base.back() == ' ')) base.pop_back();
    if (base.empty()) base = file;
    std::error_code ec;
    fs::path folder = type / base;
    for (int n = 2; fs::exists(folder, ec) || fs::exists(LegacyName(folder), ec); n++)
        folder = type / (base + " (" + std::to_string(n) + ")");
    return folder;
}

// a type's packages whose file name starts with prefix, kept in a host folder of their own (xam::SplitContent)
struct Split {
    uint32_t type;
    std::string prefix;
    fs::path host;
};
std::vector<Split> g_splits;  // set again to move a split, e.g. with the signed in player

// the host folders a user's packages of a type are in: the type's own, the one every profile shares (downloadable
// content is kept there), then its split ones, each once
std::vector<fs::path> TypeHosts(uint32_t user, uint32_t type) {
    std::vector<fs::path> hosts{ResolvePath(TypeFolder(user, type), 0)};
    auto add = [&](const fs::path& host) {
        if (std::find(hosts.begin(), hosts.end(), host) == hosts.end()) hosts.push_back(host);
    };
    add(ResolvePath(TypeFolder(kUserIndexNone, type), 0));
    for (const Split& s : g_splits)
        if (s.type == type) add(s.host);
    return hosts;
}

// the package's folder in host found by its file name, empty when it is not there
fs::path FindPackage(const fs::path& host, const std::string& file) {
    std::error_code ec;
    for (auto& e : fs::directory_iterator(host, ec))
        if (e.is_directory() && ReadPackage(e.path()).file == file) return e.path();
    return {};
}

// where a new package goes: its split's folder when its file name starts with the prefix
fs::path NewPackageHost(uint32_t user, uint32_t type, const std::string& file) {
    for (const Split& s : g_splits)
        if (s.type == type && file.compare(0, s.prefix.size(), s.prefix) == 0) return s.host;
    return ResolvePath(TypeFolder(user, type), 0);
}

// a package's host folder found by its file name, else when make a new one named after its display name
fs::path PackageFolder(uint32_t user, uint32_t data, bool make) {
    uint32_t type = R32(data + kContentType);
    std::string file = FileNameOf(data);
    if (!ValidFileName(file)) return {};
    for (const fs::path& host : TypeHosts(user, type))
        if (fs::path found = FindPackage(host, file); !found.empty()) return found;
    fs::path host = make ? NewPackageHost(user, type, file) : fs::path();
    return host.empty() ? host : FreeFolder(host, DisplayNameOf(data), file);
}

uint32_t Create(const fs::path& folder, uint32_t disposition, Package package, uint32_t& reported) {
    std::error_code ec;
    const bool exists = fs::exists(folder, ec);
    if (ec) return kErrorFunctionFailed;
    reported = exists ? kOpened : kCreated;
    switch (disposition) {
        case kCreateNew:
            if (exists) return kErrorAlreadyExists;
            break;
        case kOpenExisting:
        case kTruncateExisting:
            if (!exists) return kErrorPathNotFound;
            break;
        case kCreateAlways:
        case kOpenAlways:
            break;
        default:
            return kErrorInvalidParameter;
    }
    const bool reset = exists && (disposition == kCreateAlways || disposition == kTruncateExisting);
    if (exists) {
        bool current;
        const auto previous = ReadPackage(folder, &current);
        if (package.display.empty()) package.display = previous.display;
        if (!reset && current && previous.display == package.display && previous.file == package.file)
            return kErrorSuccess;
    }

    // Keep staging outside the enumerated saves. Never truncate a live .content or
    // discard an existing slot before its replacement metadata has closed successfully.
    fs::create_directories(folder.parent_path(), ec);
    if (ec) return kErrorFunctionFailed;
    const auto stage = FreeFolder(folder.parent_path().parent_path(), ".content.part", package.file);
    if (!fs::create_directory(stage, ec)) return kErrorFunctionFailed;
    const auto fresh = stage / "new";
    const auto old = stage / "old";
    auto publish = [&] {
        if (!fs::create_directory(fresh, ec)) return false;
        std::ofstream metadata(fresh / kContentInfo);
        metadata << package.display << '\n' << package.file << '\n';
        metadata.close();
        if (!metadata) return false;
        if (reset) {
            fs::rename(folder, old, ec);
            if (ec) return false;
        }
        if (exists && !reset)
            fs::rename(fresh / kContentInfo, folder / kContentInfo, ec);
        else
            fs::rename(fresh, folder, ec);
        if (!ec) return true;
        if (reset) {
            fs::rename(old, folder, ec);
            if (ec) LOGE("content: previous save retained at %s", old.string().c_str());
        }
        return false;
    };
    if (!publish()) {
        fs::remove_all(fresh, ec);
        fs::remove(stage, ec);  // Never remove a previous save if rollback failed.
        return kErrorFunctionFailed;
    }
    fs::remove_all(stage, ec);
    fs::remove(LegacyName(folder), ec);
    return kErrorSuccess;
}

std::string RootLink(const std::string& root) { return "\\??\\" + root + ":"; }

}  // namespace

namespace {

// XamContentCreate and XamContentCreateEx share their first six arguments
uint32_t CreateContent(const Args& a, uint32_t overlapped) {
    std::string root = ReadCString(a[1]);
    std::string console = PackagePath(a[0], a[2]);
    if (Managed(R32(a[2] + kContentType))) {
        if (a[5]) W32(a[5], 0);
        const auto disposition = a[3] & kDispositionMask;
        if (disposition != kOpenExisting && disposition != kOpenAlways)
            return Complete(overlapped, kErrorInvalidParameter);
        if (const auto* pack = Installed(a[2])) {
            MountFolder(console, pack->folder.string());
            if (!CreateSymbolicLink(RootLink(root), console)) return Complete(overlapped, kErrorFunctionFailed);
            if (a[4]) W32(a[4], kOpened);
            if (a[5]) W32(a[5], pack->mask);
            return Complete(overlapped, kErrorSuccess);
        }
        return Complete(overlapped, kErrorPathNotFound);
    }
    fs::path folder = PackageFolder(a[0], a[2], true);
    if (folder.empty()) return Complete(overlapped, kErrorPathNotFound);
    uint32_t reported = 0;
    uint32_t result = Create(folder, a[3] & kDispositionMask, {DisplayNameOf(a[2]), FileNameOf(a[2])}, reported);
    if (result != kErrorSuccess) return Complete(overlapped, result);
    MountFolder(console, folder.string());
    if (!CreateSymbolicLink(RootLink(root), console)) return Complete(overlapped, kErrorFunctionFailed);
    if (a[4]) W32(a[4], reported);
    if (a[5]) W32(a[5], 0);
    return Complete(overlapped, kErrorSuccess);
}

}  // namespace

// (user, root name, XCONTENT_DATA, flags, disposition out, license mask out, overlapped):
// root: becomes a link to the package's folder
XAM_EXPORT(0x258, XamContentCreate) { return CreateContent(a, a[6]); }

// as XamContentCreate with cache size and content size before the overlapped
XAM_EXPORT(0x259, XamContentCreateEx) { return CreateContent(a, a[8]); }

// (root name, overlapped)
XAM_EXPORT(0x25A, XamContentClose) {
    std::string root = RootLink(ReadCString(a[0]));
    if (std::string host = ResolvePath(root, 0); !host.empty()) CloseFilesIn(host);
    DeleteSymbolicLink(root);
    return Complete(a[1], kErrorSuccess);
}

XAM_EXPORT(0x267, XamContentFlush) {
    if (!a[0]) return Complete(a[1], kErrorInvalidParameter);
    auto root = QuerySymbolicLink(RootLink(ReadCString(a[0], 64)));
    auto host = root.empty() ? std::string() : ResolvePath(root, 0);
    if (host.empty()) return Complete(a[1], kErrorPathNotFound);
    return Complete(a[1], FlushFilesIn(host) ? kErrorSuccess : kErrorFunctionFailed);
}

XAM_EXPORT(0x266, XamContentGetLicenseMask) {
    if (!a[0]) return Complete(a[1], kErrorInvalidParameter);
    uint32_t mask = 0;
    for (const auto& pack : g_installed) mask |= pack.mask;
    W32(a[0], mask);
    return Complete(a[1], kErrorSuccess);
}

// Return the guest path that NtOpenFile can use, including the all-users DLC root.
XAM_EXPORT(0x268, XamContentResolve) {
    auto done = [&](uint32_t result) { return Complete(a[6], result); };
    if (!a[1] || !a[2]) return done(kErrorInvalidParameter);
    if (R32(a[1]) != kHardDisk) return done(kErrorDeviceNotConnected);
    const auto name = FileNameOf(a[1]);
    if (!ValidFileName(name)) return done(kErrorInvalidParameter);
    const bool managed = Managed(R32(a[1] + kContentType));
    const auto* pack = Installed(a[1]);
    if (managed && !pack) return done(kErrorPathNotFound);
    const auto path = PackagePath(pack ? kUserIndexNone : a[0], a[1]);
    std::string out = path;
    std::string link;
    constexpr std::string_view partition = "\\Device\\Harddisk0\\Partition1";
    if (a[5]) {
        auto drive = ReadCString(a[5], 64);
        if (drive.empty() || drive.size() == 64 || drive.find_first_of("\\/:") != std::string::npos)
            return done(kErrorInvalidParameter);
        link = RootLink(drive);
        out = drive + ":" + path.substr(partition.size());
    }
    if (out.size() >= a[3]) return done(kErrorInsufficientBuffer);
    auto folder = pack ? pack->folder : PackageFolder(a[0], a[1], false);
    if (folder.empty() && a[4]) {
        const auto parent = NewPackageHost(a[0], R32(a[1] + kContentType), name);
        std::error_code ec;
        if (parent.empty() || (!fs::create_directories(parent, ec) && ec)) return done(kErrorFunctionFailed);
    }
    if (!folder.empty()) MountFolder(path, folder.string());
    std::memcpy(HostPtr(a[2]), out.c_str(), out.size() + 1);
    if (!link.empty()) {
        if (!QuerySymbolicLink(link).empty()) return done(kErrorAlreadyExists);
        if (!CreateSymbolicLink(link, std::string(partition))) return done(kErrorFunctionFailed);
    }
    return done(kErrorSuccess);
}

// Both Hellboy packs contain only RKV data. Never launch the disc executable for a missing package image.
XAM_EXPORT(0x263, XamContentLaunchImage) {
    if (!a[1]) return kErrorInvalidParameter;
    const auto* pack = Installed(a[1]);
    if (!pack) return kErrorPathNotFound;
    auto name = a[2] ? ReadCString(a[2]) : "default.xex";
    if (name.empty() || name.find_first_of("\\/:") != std::string::npos) return kErrorInvalidParameter;
    std::error_code ec;
    if (!fs::is_regular_file(pack->folder / name, ec)) return kErrorNotFound;
    return 193;  // ERROR_BAD_EXE_FORMAT, no compiled content image for this title
}

// (user, XCONTENT_DATA, overlapped)
XAM_EXPORT(0x25B, XamContentDelete) {
    if (Managed(R32(a[1] + kContentType))) return Complete(a[2], kErrorInvalidParameter);
    fs::path folder = PackageFolder(a[0], a[1], false);
    std::error_code ec;
    if (folder.empty() || !fs::remove_all(folder, ec) || ec) return Complete(a[2], kErrorPathNotFound);
    fs::remove(LegacyName(folder), ec);
    return Complete(a[2], kErrorSuccess);
}

namespace {

std::vector<uint8_t> ContentItem(uint32_t type, const fs::path& folder) {
    std::vector<uint8_t> item(kContentDataSize, 0);
    auto put32 = [&](uint32_t at, uint32_t v) {
        for (int i = 0; i < 4; i++) item[at + i] = uint8_t(v >> (24 - 8 * i));
    };
    put32(kContentDevice, kHardDisk);
    put32(kContentType, type);
    auto [display, file] = ReadPackage(folder);
    for (size_t i = 0; i < std::min<size_t>(display.size(), kDisplayNameChars - 1); i++)
        item[kContentDisplayName + i * 2 + 1] = uint8_t(display[i]);
    std::memcpy(&item[kContentFileName], file.data(), std::min<size_t>(file.size(), kFileNameChars - 1));
    return item;
}

}  // namespace

// (user, device, content type, flags, items per call, buffer size out, handle out)
XAM_EXPORT(0x25C, XamContentCreateEnumerator) {
    auto e = std::make_shared<Enumerator>();
    e->item_size = kContentDataSize;
    e->per_call = std::max(a[4], 1u);
    if (Managed(a[2])) {
        for (const auto& pack : g_installed) e->items.push_back(ContentItem(a[2], pack.folder));
    } else {
        std::error_code ec;
        for (const fs::path& host : TypeHosts(a[0], a[2]))
            for (auto& entry : fs::directory_iterator(host, ec))
                if (entry.is_directory()) e->items.push_back(ContentItem(a[2], entry.path()));
    }
    if (a[5]) W32(a[5], e->per_call * kContentDataSize);
    W32(a[6], NewEnumerator(e));
    return kErrorSuccess;
}

static std::vector<uint8_t> HardDiskItem() {
    constexpr uint64_t kTotal = 16ull << 30;
    constexpr uint64_t kFree = 8ull << 30;
    constexpr char kName[] = "Hard Drive";
    std::vector<uint8_t> d(0x50);
    ppc_st32(d.data(), kHardDisk);
    ppc_st32(d.data() + 4, kHardDisk);
    ppc_st64(d.data() + 8, kTotal);
    ppc_st64(d.data() + 0x10, kFree);
    for (uint32_t i = 0; kName[i]; i++) d[0x19 + i * 2] = uint8_t(kName[i]);
    return d;
}

// (content type, flags, items per call, size out, handle out)
XAM_EXPORT(0x25D, XamContentCreateDeviceEnumerator) {
    if (!a[2] || !a[4] || a[2] > UINT32_MAX / 0x50) return kErrorInvalidParameter;
    auto e = std::make_shared<Enumerator>();
    e->items.push_back(HardDiskItem());
    e->item_size = uint32_t(e->items.front().size());
    e->per_call = a[2];
    if (a[3]) W32(a[3], e->per_call * e->item_size);
    W32(a[4], NewEnumerator(e));
    return kErrorSuccess;
}

XAM_EXPORT(0x25E, XamContentGetDeviceData) {
    if (!a[1]) return kErrorInvalidParameter;
    auto d = HardDiskItem();
    std::memcpy(HostPtr(a[1]), d.data(), d.size());
    return kErrorSuccess;
}

// (device, name out, length in characters)
XAM_EXPORT(0x25F, XamContentGetDeviceName) {
    constexpr char kName[] = "Hard Drive";
    if (a[2] < sizeof(kName)) return kErrorInsufficientBuffer;
    for (uint32_t i = 0; i < sizeof(kName); i++) W16(a[1] + i * 2, uint8_t(kName[i]));
    return kErrorSuccess;
}

// LIVE header thumbnails are read from the verified package. Saved games keep their own thumbnail.
constexpr size_t kThumbnailLimit = 0x4000;
XAM_EXPORT(0x260, XamContentSetThumbnail) {
    if (!a[1] || !a[2] || !a[3] || a[3] > kThumbnailLimit || Managed(R32(a[1] + kContentType)))
        return Complete(a[4], kErrorInvalidParameter);
    auto folder = PackageFolder(a[0], a[1], false);
    if (folder.empty()) return Complete(a[4], kErrorPathNotFound);
    std::ofstream f(folder / kContentThumbnail, std::ios::binary);
    f.write(static_cast<const char*>(HostPtr(a[2])), a[3]);
    f.close();
    return Complete(a[4], f ? kErrorSuccess : kErrorFunctionFailed);
}

XAM_EXPORT(0x261, XamContentGetThumbnail) {
    auto done = [&](uint32_t result) { return Complete(a[4], result); };
    if (!a[1] || !a[3]) return done(kErrorInvalidParameter);
    const uint32_t capacity = R32(a[3]);
    W32(a[3], 0);
    std::vector<uint8_t> image;
    if (auto* pack = Installed(a[1])) {
        image = pack->thumbnail;
    } else if (!Managed(R32(a[1] + kContentType))) {
        auto folder = PackageFolder(a[0], a[1], false);
        if (folder.empty()) return done(kErrorPathNotFound);
        std::ifstream f(folder / kContentThumbnail, std::ios::binary | std::ios::ate);
        const auto n = f.tellg();
        if (!f || n <= 0 || n > std::streamoff(kThumbnailLimit)) return done(kErrorNotFound);
        image.resize(size_t(n));
        if (!f.seekg(0).read(reinterpret_cast<char*>(image.data()), n)) return done(kErrorFunctionFailed);
    }
    if (image.empty()) return done(kErrorNotFound);
    W32(a[3], uint32_t(image.size()));
    if (a[2]) {
        if (capacity < image.size()) return done(kErrorInsufficientBuffer);
        std::memcpy(HostPtr(a[2]), image.data(), image.size());
    }
    return done(kErrorSuccess);
}

// (device, overlapped): the hard disk is always there
XAM_EXPORT(0x265, XamContentGetDeviceState) { return Complete(a[1], kErrorSuccess); }

// (user, XCONTENT_DATA, is creator out, XUID out, overlapped)
XAM_EXPORT(0x262, XamContentGetCreator) {
    if (a[2]) W32(a[2], 1);
    if (a[3]) W64(a[3], kOfflineXuid);
    return Complete(a[4], kErrorSuccess);
}

}  // namespace kernel

namespace xam {

void MountContent(uint32_t type, const std::string& host) {
    for (uint32_t user : {0u, kUserIndexNone}) kernel::MountFolder(kernel::TypeFolder(user, type), host);
}

void ConfigureMarketplace(std::span<const MarketplaceSource> sources, bool enabled) {
    kernel::g_sources = sources;
    kernel::g_marketplace_enabled = enabled;
}

namespace {

bool VerifyFiles(const fs::path& folder, const xex::Package& package) {
    std::error_code ec;
    if (fs::is_symlink(folder, ec) || ec) return false;
    std::array<char, 65536> buffer;
    for (const auto& file : package.files) {
        std::string name = file.name;
        std::replace(name.begin(), name.end(), '\\', '/');
        auto path = folder / name;
        if (fs::file_size(path, ec) != file.data.size() || ec || fs::is_symlink(path, ec) || ec) return false;
        std::ifstream input(path, std::ios::binary);
        if (!input) return false;
        for (size_t i = 0; i < file.data.size(); i += buffer.size()) {
            size_t n = std::min(buffer.size(), file.data.size() - i);
            if (!input.read(buffer.data(), n) || std::memcmp(buffer.data(), file.data.data() + i, n)) return false;
        }
    }
    return true;
}

// Publish a complete directory. A failed attempt must never look installed,
// and files from earlier runs remain untouched.
bool Publish(const fs::path& host, const xex::PackageInfo& info, const xex::Package& package, fs::path& folder) {
    std::error_code ec;
    fs::create_directories(host, ec);
    if (ec) return false;
    const auto part = kernel::FreeFolder(host.parent_path(), info.content_id + ".part", info.content_id);
    if (!fs::create_directory(part, ec)) return false;
    auto write = [&] {
        for (const auto& file : package.files) {
            std::string name = file.name;
            std::replace(name.begin(), name.end(), '\\', '/');
            if (name.empty() || name.front() == '/' || name.find(':') != std::string::npos ||
                name.find('\0') != std::string::npos) return false;
            const auto relative = fs::path(name);
            for (const auto& component : relative)
                if (component == ".." || component == "." || component.empty()) return false;
            const auto path = part / relative;
            fs::create_directories(path.parent_path(), ec);
            if (ec) return false;
            std::ofstream out(path, std::ios::binary);
            out.write(reinterpret_cast<const char*>(file.data.data()), std::streamsize(file.data.size()));
            out.close();
            if (!out) return false;
        }
        std::ofstream metadata(part / kernel::kContentInfo);
        metadata << info.display_name << "\n" << info.content_id << "\n";
        metadata.close();
        return bool(metadata);
    };
    if (write()) {
        folder = kernel::FreeFolder(host, info.display_name, info.content_id);
        fs::rename(part, folder, ec);
        if (!ec) return true;
    }
    fs::remove_all(part, ec);
    return false;
}

bool InstallPack(const fs::path& path, const fs::path& host, const MarketplaceSource* source,
                 const kernel::InstalledPack* existing = nullptr) {
    xex::PackageInfo info;
    const auto title = kernel::LoadedImage().title_id;
    if (!xex::ReadPackageInfo(path, info) || info.content_type != xex::kMarketplaceContent ||
        info.title_id != title || (source && !std::string_view(source->file).starts_with(info.content_id))) {
        if (source) LOGE("content: missing or mismatched marketplace package %s", source->file);
        return false;
    }
    auto folder = kernel::FindPackage(host, info.content_id);
    if (!source && !folder.empty()) return true;
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    const auto length = f.tellg();
    if (length <= 0 || (source && uint64_t(length) != source->bytes)) {
        LOGE("content: %s: unreadable or wrong size", info.display_name.c_str());
        return false;
    }
    std::vector<uint8_t> data(static_cast<size_t>(length));
    f.seekg(0).read(reinterpret_cast<char*>(data.data()), std::streamsize(data.size()));
    xex::Package package;
    std::string error = "read or digest check failed";
    if (!f || (source && app::Sha1(data) != source->sha1) || !package.Load(data, error) ||
        package.title_id != title || package.files.empty()) {
        LOGE("content: %s: %s", path.filename().string().c_str(), error.c_str());
        return false;
    }
    if (folder.empty()) {
        if (!Publish(host, info, package, folder)) {
            LOGE("content: %s could not be installed", info.display_name.c_str());
            return false;
        }
        LOGR("content: %s installed in %s", info.display_name.c_str(), folder.string().c_str());
    }
    if (!source) return true;
    const auto metadata = kernel::ReadPackage(folder);
    if (metadata.file != info.content_id || metadata.display != info.display_name || !VerifyFiles(folder, package)) {
        LOGE("content: %s cache differs from source", info.display_name.c_str());
        return false;
    }
    if (existing) return existing->id == info.content_id && existing->folder == folder;
    kernel::InstalledPack pack{folder, info.content_id, GlobalLicenseMask(data), {}};
    constexpr size_t offset = 0x171A;
    if (data.size() >= offset) {
        const uint32_t bytes = ppc_ld32(data.data() + offset - 8);
        if (bytes <= kernel::kThumbnailLimit && bytes <= data.size() - offset)
            pack.thumbnail.assign(data.begin() + offset, data.begin() + offset + bytes);
    }
    kernel::g_installed.push_back(std::move(pack));
    if (source->on_verified) source->on_verified(folder.string());
    LOGR("content: %s verified, %zu files", info.display_name.c_str(), package.files.size());
    return true;
}

}  // namespace

std::vector<std::string> InstalledContentNames() {
    std::vector<std::string> names;
    for (const auto& pack : kernel::g_installed) names.push_back(kernel::ReadPackage(pack.folder).display);
    return names;
}

// Hellboy installs its two data packs at boot. Repeat requests can restore a missing cache
// from the same staged LIVE bytes, without changing the set of packs seen by guest threads.
XAM_EXPORT(0x26A, XamContentInstall) {
    using namespace kernel;
    if (!a[1] || a[1] > UINT32_MAX - kContentDataSize ||
        !mem::IsCommitted(a[1]) || !mem::IsCommitted(a[1] + kContentDataSize - 1)) return kErrorInvalidParameter;
    const auto* pack = Installed(a[1]);
    if (!pack || !g_marketplace_enabled) return kErrorNotFound;
    if (R32(a[1]) != kHardDisk) return kErrorDeviceNotConnected;
    const auto game = ResolvePath("game:\\", 0);
    if (game.empty()) return kErrorPathNotFound;
    for (const auto& source : g_sources) {
        if (!std::string_view(source.file).starts_with(pack->id)) continue;
        const auto path = fs::path(game) / "dlc-packages" / Hex(LoadedImage().title_id, 8) /
                          Hex(xex::kMarketplaceContent, 8) / source.file;
        return InstallPack(path, pack->folder.parent_path(), &source, pack) ? kErrorSuccess : kErrorFunctionFailed;
    }
    return kErrorNotFound;
}

std::string InstallContent(const std::string& dir) {
    kernel::g_installed.clear();
    fs::path host = kernel::ResolvePath(kernel::TypeFolder(kUserIndexNone, xex::kMarketplaceContent), 0);
    if (kernel::g_sources.empty()) {
        if (!host.empty())
            for (const auto& path : xex::PackagesIn(dir)) InstallPack(path, host, nullptr);
        return {};
    }
    const auto root = fs::path(dir) / "dlc-packages" / kernel::Hex(kernel::LoadedImage().title_id, 8) /
                      kernel::Hex(xex::kMarketplaceContent, 8);
    for (const auto& source : kernel::g_sources) {
        const auto path = root / source.file;
        std::error_code ec;
        if (!fs::exists(path, ec) && !ec) continue;
        if (!kernel::g_marketplace_enabled)
            return "The installed add-ons need the matching title update. Restore the update in assets/title-update.";
        if (ec || host.empty() || !InstallPack(path, host, &source))
            return "An installed add-on or its cached files could not be verified. Check the game log for the affected pack.";
    }
    return {};
}

void SplitContent(uint32_t type, const std::string& prefix, const std::string& host) {
    std::error_code ec;
    fs::create_directories(host, ec);
    auto same = [&](const kernel::Split& s) { return s.type == type && s.prefix == prefix; };
    auto it = std::find_if(kernel::g_splits.begin(), kernel::g_splits.end(), same);
    if (it != kernel::g_splits.end()) it->host = host;
    else kernel::g_splits.push_back({type, prefix, host});
    LOGR("files: content %X starting %s is kept in %s", type, prefix.c_str(), host.c_str());
}

}  // namespace xam
