// Uses the two staged LIVE packages and production XAM handlers with a private test disk.
#include <cassert>
#include <chrono>
#include <unordered_map>
#include "kernel/crypto.h"
#include "common/bindings.h"
#include "common/fps.h"
#include "common/graphics_options.h"
#include "common/prompts.h"
#include "common/input.h"
#include "common/rexliveless.h"
#include "xam/content.cpp"

namespace {
std::array<uint8_t, 0x10000> guest{};
kernel::ExportFn exports[1024]{};
std::shared_ptr<xam::Enumerator> enumerator;
std::unordered_map<std::string, std::string> mounts, links;
std::string flushed;
bool can_flush = false;
uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args) {
    PPCContext ctx{};
    std::copy(args.begin(), args.end(), ctx.r + 3);
    assert(exports[ordinal]);
    exports[ordinal](ctx, guest.data());
    return uint32_t(ctx.r[3]);
}
}

namespace hellboy {
app::DrawPlacement DrawPlacement(const gpu::State&, const gpu::DrawArgs&, uint32_t, uint32_t) { std::abort(); }
int PrepareShaders(const std::filesystem::path&) { std::abort(); }
void Frame() { std::abort(); }
void prompts::Install() {}
void fps::Load(const void*) { std::abort(); }
void fps::Save(void*) { std::abort(); }
void graphics::Load(const void*) { std::abort(); }
void graphics::Save(void*) { std::abort(); }
void bindings::Load(const void*) { std::abort(); }
void bindings::Save(void*) { std::abort(); }
bool Message(void*, uint32_t, uintptr_t, intptr_t, intptr_t*) { std::abort(); }
void Pad(int, input::Pad&, bool) { std::abort(); }
bool InitGuide(const std::filesystem::path&, std::filesystem::path&, std::string&) { std::abort(); }
void DrawGuide(double) { std::abort(); }
void ShutdownGuide() { std::abort(); }
bool GuideOpen() { std::abort(); }
}
namespace app {
std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t state[128], hash[20];
    crypto::ShaInit(state);
    crypto::ShaUpdate(state, data.data(), data.size());
    crypto::ShaFinal(state, hash);
    std::string hex;
    for (auto byte : hash) {
        char text[3];
        std::snprintf(text, sizeof text, "%02x", unsigned(byte));
        hex += text;
    }
    return hex;
}
}
namespace logx { void Write(Level, const char*, ...) {} }
namespace mem { bool IsCommitted(uint32_t va) { return va < guest.size(); } }
bool xex::Image::Patch(const std::vector<uint8_t>&, std::string&) { std::abort(); }
namespace kernel {
uint8_t* g_base = guest.data();
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Xam && ordinal < 1024 && !exports[ordinal]);
    exports[ordinal] = fn;
}
const xex::Image& LoadedImage() {
    static xex::Image image;
    image.title_id = 0x4B4E07D3;
    return image;
}
std::string ReadCString(uint32_t p, size_t max) {
    assert(p && p + max <= guest.size());
    auto* s = static_cast<const char*>(HostPtr(p));
    return {s, strnlen(s, max)};
}
void MountFolder(const std::string& path, const std::string& host) { mounts[path] = host; }
std::string ResolvePath(const std::string& path, uint32_t) {
    const auto& target = links.contains(path) ? links.at(path) : path;
    return mounts.contains(target) ? mounts.at(target) : "";
}
bool CreateSymbolicLink(const std::string& link, const std::string& path) { return links.emplace(link, path).second; }
std::string QuerySymbolicLink(const std::string& link) { return links.contains(link) ? links.at(link) : ""; }
bool DeleteSymbolicLink(const std::string& link) { return links.erase(link) != 0; }
bool FlushFilesIn(const std::string& host) { flushed = host; return can_flush; }
void CloseFilesIn(const std::string&) {}
}
namespace xam {
uint32_t Complete(uint32_t overlapped, uint32_t result, uint32_t) { assert(!overlapped); return result; }
uint32_t NewEnumerator(std::shared_ptr<Enumerator> e) { enumerator = std::move(e); return 71; }
}

int main() {
    using namespace kernel;
    using namespace xam;
    const auto root = fs::canonical("out") / ("test-content-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(root)) return 1;
    constexpr uint32_t data = 0x100, size = 0x300, handle = 0x304, name = 0x308, out = 0x1000;
    constexpr uint32_t type = xex::kMarketplaceContent;
    MountContent(type, (root / "packs").string());
    MountFolder("game:\\", "assets");
    app::kGame.loaded();
    assert(InstallContent(root.string()).empty() && g_installed.empty());
    assert(InstallContent("assets").empty() && g_installed.size() == 2);
    const auto names = InstalledContentNames();
    assert(names.size() == 2 && !names[0].empty() && !names[1].empty() && names[0] != names[1]);
    assert(call(0x26A, {0, UINT32_MAX}) == kErrorInvalidParameter);
    assert(call(0x26A, {0, 0xFFFF}) == kErrorInvalidParameter);
    W32(size, UINT32_MAX);
    assert(call(0x266, {size}) == 0 && R32(size) == 0);
    assert(call(0x266, {0}) == kErrorInvalidParameter);
    assert(call(0x25D, {type, 0, 0, size, handle}) == kErrorInvalidParameter);
    assert(call(0x25D, {type, 0, UINT32_MAX, size, handle}) == kErrorInvalidParameter);
    assert(!call(0x25D, {type, 0, 2, size, handle}) && R32(size) == 0xA0 && R32(handle) == 71);
    assert(enumerator->items.size() == 1 && enumerator->item_size == 0x50);
    assert(!call(0x25E, {kHardDisk, out}) && R32(out) == kHardDisk);
    assert(!std::memcmp(HostPtr(out), enumerator->items[0].data(), 0x50));
    assert(!call(0x25C, {0, kHardDisk, type, 0, 2, size, handle}) && enumerator->items.size() == 2);
    std::memcpy(HostPtr(name), "pack", 5);
    for (const auto& item : enumerator->items) {
        std::memcpy(HostPtr(data), item.data(), item.size());
        auto* pack = Installed(data);
        assert(pack && pack->mask == 0 && pack->thumbnail.size() == 0x1F8F);
        assert(fs::canonical(pack->folder).parent_path() == root / "packs");
        fs::rename(pack->folder, root / pack->folder.filename());
        assert(!call(0x26A, {0, data}) && names == InstalledContentNames());
        W32(size, 0);
        assert(!call(0x261, {0, data, 0, size}) && R32(size) == 0x1F8F);
        W32(size, R32(size) - 1);
        std::memset(HostPtr(out), 0xCD, 0x2000);
        assert(call(0x261, {0, data, out, size}) == kErrorInsufficientBuffer);
        assert(R32(size) == 0x1F8F && R32(out) == 0xCDCDCDCD);
        assert(!call(0x261, {0, data, out, size}) && R32(out) == 0x89504E47);
        assert(!std::memcmp(HostPtr(out), pack->thumbnail.data(), R32(size)) && R8(out + R32(size)) == 0xCD);
        assert(call(0x260, {0, data, out, 64}) == kErrorInvalidParameter);
        assert(call(0x263, {0, data}) == kErrorNotFound);
        auto path = TypeFolder(kUserIndexNone, type) + "\\" + pack->id;
        assert(call(0x268, {0, data, out, uint32_t(path.size())}) == kErrorInsufficientBuffer);
        assert(!call(0x268, {0, data, out, uint32_t(path.size()+1)}) && ReadCString(out) == path);
        assert(ResolvePath(path, 0) == pack->folder.string());
        assert(call(0x267, {name}) == kErrorPathNotFound);
        assert(!call(0x258, {0, name, data, kOpenExisting}));
        can_flush = false;
        assert(call(0x267, {name}) == kErrorFunctionFailed && flushed == pack->folder.string());
        can_flush = true;
        assert(!call(0x267, {name}) && !call(0x25A, {name}));
    }
    std::memcpy(HostPtr(data + kContentFileName), "..", 3);
    assert(call(0x268, {0, data, out, 512}) == kErrorInvalidParameter);
    MountContent(1, (root / "saves").string());
    fs::create_directories(root / "saves" / "slot");
    W32(data + kContentType, 1);
    std::memcpy(HostPtr(data + kContentFileName), "slot", 5);
    std::memset(HostPtr(out), 0xEA, 64);
    assert(!call(0x260, {0, data, out, 64}));
    assert(call(0x260, {0, data, out, 0x4001}) == kErrorInvalidParameter);
    std::memset(HostPtr(out), 0xCD, 65);
    W32(size, 64);
    assert(!call(0x261, {0, data, out, size}) && R32(size) == 64);
    assert(R32(out) == 0xEAEAEAEA && R8(out + 63) == 0xEA && R8(out + 64) == 0xCD);

    // A failed metadata replacement must not orphan an existing profile or remove its legacy name.
    const auto saves = root / "saves";
    const auto slot = saves / "slot";
    std::memcpy(HostPtr(name), "save", 5);
    auto open = [&](const char* file, const char* display, uint32_t disposition) {
        std::memset(HostPtr(data), 0, kContentDataSize);
        W32(data, kHardDisk);
        W32(data + kContentType, 1);
        std::memcpy(HostPtr(data + kContentFileName), file, std::strlen(file));
        for (uint32_t i = 0; display[i]; ++i) W16(data + kContentDisplayName + 2 * i, display[i]);
        return call(0x259, {0, name, data, disposition, out});
    };
    auto close = [&] { assert(!call(0x25A, {name}) && links.empty()); };
    std::ofstream(LegacyName(slot)) << "Legacy\n";
    std::ofstream(slot / "progress") << "checkpoint";
    fs::create_directory(slot / kContentInfo);  // block the atomic rename
    assert(open("slot", "Updated", kOpenExisting) == kErrorFunctionFailed && links.empty());
    assert(fs::exists(LegacyName(slot)) && fs::file_size(slot / "progress") == 10);
    fs::remove(slot / kContentInfo);
    assert(!open("slot", "", kOpenExisting) && R32(out) == kOpened);
    close();
    assert(!fs::exists(LegacyName(slot)) && ReadPackage(slot).display == "Legacy");
    assert(!open("slot", "", kTruncateExisting));
    close();
    assert(!fs::exists(slot / "progress") && ReadPackage(slot).file == "slot");

    constexpr auto file = "HELLBOY.SAV";
    const auto profile = saves / "Single Player";
    const auto info = profile / kContentInfo;
    assert(!open(file, "Single Player", kCreateNew) && R32(out) == kCreated);
    close();
    std::ofstream(profile / file) << "checkpoint";
    // A Windows profile copied to Linux must open without rewriting metadata.
    std::ofstream(info, std::ios::binary) << "Single Player\r\nHELLBOY.SAV\r\n";
    assert(ReadPackage(profile).display == "Single Player" && FindPackage(saves, file) == profile);
    fs::last_write_time(info, fs::last_write_time(info) - std::chrono::hours(1));
    const auto before = fs::last_write_time(info);
#ifdef _WIN32
    fs::permissions(info, fs::perms::owner_read);
    assert(open(file, "Single Player 10%", kOpenAlways) == kErrorFunctionFailed && links.empty());
    assert(ReadPackage(profile).display == "Single Player");
#endif
    assert(!open(file, "", kOpenExisting) && R32(out) == kOpened);
    close();
    assert(fs::last_write_time(info) == before);
#ifdef _WIN32
    fs::permissions(info, fs::perms::all);
#endif
    assert(!open(file, "Single Player 10%", kOpenAlways));
    close();
    assert(FindPackage(saves, file) == profile && ReadPackage(profile).display == "Single Player 10%");
    assert(fs::file_size(profile / file) == 10);
    assert(!fs::exists(root / ".content.part"));

    std::ofstream(root / "blocked") << "keep";
    MountContent(1, (root / "blocked").string());
    assert(open(file, "Single Player", kCreateNew) == kErrorFunctionFailed && links.empty());
    assert(fs::file_size(root / "blocked") == 4);
    assert(fs::canonical(root) == root && root.parent_path() == fs::canonical("out"));
    fs::remove_all(root);
    std::puts("PASS both verified packs, cache recovery, license, bounded thumbnails, resolve, device enumeration, flush, save metadata and failure recovery");
}
