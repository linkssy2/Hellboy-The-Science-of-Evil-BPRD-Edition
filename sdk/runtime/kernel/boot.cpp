#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#undef CreateSymbolicLink  // windows.h's would rename kernel::CreateSymbolicLink
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <thread>

#include "app/app.h"
#include "cpu/dispatch.h"
#include "kernel/kernel.h"
#include "kernel/resource_preload.h"
#include "xam/xam.h"
#include "xex/package.h"

namespace kernel {

namespace {

std::mutex preload_mutex;
std::jthread preload_worker;

uint64_t AvailablePreloadMemory() {
#ifdef _WIN32
    MEMORYSTATUSEX mem{sizeof(mem)};
    if (GlobalMemoryStatusEx(&mem)) return std::min(mem.ullAvailPhys, mem.ullAvailPageFile);
#elif defined(_SC_AVPHYS_PAGES)
    const long pages = sysconf(_SC_AVPHYS_PAGES), page_size = sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0) return uint64_t(pages) * uint64_t(page_size);
#endif
    return 0;
}

void StopResourcePreload() {
    std::lock_guard lock(preload_mutex);
    if (preload_worker.joinable()) {
        preload_worker.request_stop();
        preload_worker.join();
    }
}

void WarmResources(std::stop_token stop) {
#ifdef _WIN32
    // Background mode gives guest reads precedence when both need the same storage device.
    if (!SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN))
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
    const uint64_t budget = preload::Budget(AvailablePreloadMemory());
    if (!budget) { LOGR("resource preload: skipped under memory pressure"); return; }
    const auto start = std::chrono::steady_clock::now();
    auto scratch = std::make_unique_for_overwrite<uint8_t[]>(preload::kScratchSize);
    unsigned complete = 0, unavailable = 0;
    uint64_t read = 0;
    bool stopped = false;
    LOGR("resource preload: warming %zu mounted assets, up to %llu MiB", app::kGame.preload_files.size(),
         (unsigned long long)(budget / preload::kMiB));
    for (const char* name : app::kGame.preload_files) {
        if (stop.stop_requested() || read >= budget) break;
        const auto r = preload::ReadGameAsset(name, {scratch.get(), preload::kScratchSize}, budget - read,
            stop, [] { return AvailablePreloadMemory() > preload::kReserve; });
        read += r.bytes;
        if (r.status == preload::Status::Stopped) { stopped = true; break; }
        if (r.status == preload::Status::Complete) ++complete;
        if (r.status == preload::Status::Unavailable) ++unavailable;
    }
    LOGR("resource preload: %llu bytes in %.1f ms, %u/%zu complete, %u unavailable, %s",
         (unsigned long long)read, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now()-start).count(),
         complete, app::kGame.preload_files.size(), unavailable,
         stopped || stop.stop_requested() ? "stopped" : read == budget ? "budget reached" : "finished");
}

void StartResourcePreload() {
    if (app::kGame.preload_files.empty()) return;
    const char* setting = std::getenv("XEX_PRELOAD_RESOURCES");
    if (setting && std::strcmp(setting, "0") == 0) { LOGR("resource preload: disabled"); return; }
    try {
        std::lock_guard lock(preload_mutex);
        preload_worker = std::jthread([](std::stop_token stop) {
            try { WarmResources(stop); }
            catch (const std::exception& e) { LOGR("resource preload: stopped (%s)", e.what()); }
        });
    } catch (const std::exception& e) { LOGR("resource preload: worker unavailable (%s)", e.what()); }
}

xex::Image g_image;

// an import variable holds the export's address: a kernel variable, or a host thunk that calls the function
void BindImportVariables(const xex::Image& img) {
    size_t missing = 0;
    for (const xex::ImportLibrary& lib : img.import_libraries) {
        Library which = LibraryFromName(lib.name.c_str());
        for (const xex::Import& im : lib.imports) {
            if (im.function) continue;
            uint32_t address = ExportAddress(which, im.ordinal);
            W32(im.record, address);
            if (address) continue;
            missing++;
            LOGR("imports: %s 0x%X has no export for its variable", lib.name.c_str(), im.ordinal);
        }
    }
    LOGR("imports: variables bound, %zu missing", missing);
}

void LogImage(const xex::Image& img) {
    LOGR("boot: title %08X, base %08X, entry %08X, %zu sections", img.title_id, img.base, img.entry,
         img.sections.size());
    for (const xex::Library& l : img.libraries)
        LOGR("boot: library %-8s %u.%u.%u", l.name.c_str(), l.major, l.minor, l.build);
}

bool SameBytes(const std::filesystem::path& path, const std::vector<uint8_t>& data) {
    std::error_code ec;
    if (std::filesystem::file_size(path, ec) != data.size()) return false;
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> have((std::istreambuf_iterator<char>(f)), {});
    return have == data;
}

// update:, the title update's files as the console mounts them for the title, written out beside the hard disk
void MountUpdate(const xex::Package& update, const std::string& data_dir) {
    std::filesystem::path dir = std::filesystem::path(data_dir) / "update";
    for (const xex::Package::File& file : update.files) {
        std::string name = file.name;
        std::replace(name.begin(), name.end(), '\\', '/');
        std::filesystem::path host = dir / name;
        if (SameBytes(host, file.data)) continue;
        std::error_code ec;
        std::filesystem::create_directories(host.parent_path(), ec);
        std::ofstream(host, std::ios::binary).write(reinterpret_cast<const char*>(file.data.data()), file.data.size());
    }
    MountFolder("\\Device\\Update", dir.string());
    CreateSymbolicLink("\\??\\update:", "\\Device\\Update");
}

}  // namespace

const xex::Image& LoadedImage() { return g_image; }

bool Boot(const std::vector<uint8_t>& xex, const std::vector<uint8_t>& update, const std::string& xex_name,
          const std::string& game_dir, const std::string& data_dir, std::string* content_error) {
    if (content_error) content_error->clear();
    StopResourcePreload();
    if (!mem::Init()) return false;
    g_base = mem::Base();
    std::string err;
    xex::Package package;
    if (!g_image.Load(xex, err)) {
        LOGE("boot: %s: %s", xex_name.c_str(), err.c_str());
        return false;
    }
    if (!update.empty() && (!package.Load(update, err) || !xex::ApplyUpdate(package, xex_name, g_image, err))) {
        LOGE("boot: title update: %s", err.c_str());
        return false;
    }
    const xex::Image& img = g_image;
    if (img.entry != dispatch::EntryPoint()) {
        LOGE("boot: %s entry %08X does not match the recompiled entry %08X, wrong executable", xex_name.c_str(),
             img.entry, dispatch::EntryPoint());
        return false;
    }
    LogImage(img);
    mem::ReserveImage(img.base, uint32_t(img.memory.size()));
    std::memcpy(g_base + img.base, img.memory.data(), img.memory.size());
    if (app::kGame.loaded) app::kGame.loaded();

    InitKernelData(img);
    dispatch::Init();
    BindImportVariables(img);
    MountDefaults(game_dir, data_dir);
    if (!update.empty()) MountUpdate(package, data_dir);
    if (auto error = xam::InstallContent(game_dir); !error.empty()) {
        LOGE("boot: %s", error.c_str());
        if (content_error) *content_error = error;
        return false;
    }
    if (preload::on_mounted) preload::on_mounted(AvailablePreloadMemory());
    StartResourcePreload();
    SetTlsTemplate(img.tls.raw_data, img.tls.raw_size, img.tls.data_size);

    ThreadStart start;
    start.stack_size = img.stack_size;
    start.start_routine = img.entry;
    StartThread(CreateThread(start));
    return true;
}

#ifdef _WIN32
constexpr char kExeSuffix[] = ".exe";
#else
constexpr char kExeSuffix[] = "";
#endif

std::filesystem::path ExecutablePath(const char* exe) { return app::ExeDir() / (std::string(exe) + kExeSuffix); }

bool ExecutableExists(const char* exe) {
    std::error_code ec;
    return exe && std::filesystem::exists(ExecutablePath(exe), ec);
}

void Relaunch(const char* exe) {
    StopResourcePreload();
    std::filesystem::path path;
    if (ExecutableExists(exe)) {
        path = ExecutablePath(exe);
    } else {
#ifdef _WIN32
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        path = self;
#else
        char self[4096] = {};
        ssize_t n = readlink("/proc/self/exe", self, sizeof(self) - 1);
        path = std::string(self, n > 0 ? size_t(n) : 0);
#endif
    }
    g_relaunching = true;
    xam::CloseSockets();
    app::HandOver(path);
}

void Shutdown(int code) {
    StopResourcePreload();
    if (app::kGame.shutdown) app::kGame.shutdown();
    LOGR("Exit (%d)", code);
    logx::Flush();
    std::_Exit(code);
}

}  // namespace kernel
