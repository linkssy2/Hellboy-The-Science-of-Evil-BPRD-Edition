#include "gpu/compiler.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// IUnknown and IStream, which a lean windows.h leaves out
#include <objidl.h>
#include <dxcapi.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#else
#include <dxcapi.h>
#include <cerrno>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "app/app.h"
#include "core/log.h"

namespace gpu {

namespace {

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
using CacheFile = HANDLE;
const CacheFile kInvalidFile = INVALID_HANDLE_VALUE;
#else
template<class T> struct ComPtr : CComPtr<T> { T* Get() const { return this->p; } };
using CacheFile = int;
constexpr CacheFile kInvalidFile = -1;
#endif

// raise when the translator's output changes for the same microcode
constexpr uint64_t kCacheVersion = 2;
constexpr uint64_t kCheckSeed = 0x5EC0D0C4EC4ull;  // the second source hash, so a key collision is a miss
constexpr uint32_t kShaderMagic[kShaderTargets] = {0x4C495844, 0x43425844, 0x56525053};
constexpr const char* kShaderFiles[kShaderTargets] = {"shaders.bin", "shaders_dxbc.bin", "shaders_spirv.bin"};
constexpr uint64_t kMaxShaderFile = 2ull << 30;  // a bigger file is started over, a whole ReadFile stays under 4 GB

// cache\shaders.bin: the header, then a Record and its DXIL per shader as it is compiled, by every process sharing
// the folder; a cut off tail is dropped at the next start
struct FileHeader {
    uint32_t magic;
    uint32_t version;
};
struct Record {
    uint64_t key;
    uint64_t check;
    uint32_t size;
    uint32_t sum;  // low half of Hash64 over the DXIL
};

struct Shaders {
    struct Entry {
        uint64_t check;
        size_t offset;
        uint32_t size;
    };
    std::mutex lock;
    bool opened = false;
    std::vector<uint8_t> data;  // the file's records, then those added this run
    std::unordered_map<uint64_t, Entry> index;
    CacheFile file = kInvalidFile;
    ShaderTarget target = ShaderTarget::Dxil;
};

struct Pool {
    std::mutex lock;
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    bool started = false;
};

// never freed: build threads may still run at exit
Shaders& S(ShaderTarget target) {
    static Shaders* s = new Shaders[kShaderTargets];
    static std::once_flag made;
    std::call_once(made, [] {
        for (size_t i = 0; i < kShaderTargets; ++i) s[i].target = ShaderTarget(i);
    });
    return s[size_t(target)];
}
Pool& P() {
    static Pool* p = new Pool;
    return *p;
}

DxcCreateInstanceProc LoadDxc() {
#ifdef _WIN32
    HMODULE m = LoadLibraryW(L"dxcompiler.dll");
    auto create = m ? reinterpret_cast<DxcCreateInstanceProc>(GetProcAddress(m, "DxcCreateInstance")) : nullptr;
    if (!create) LOGE("dxcompiler.dll was not found beside the exe, shaders cannot be built");
#else
    void* m = dlopen("libdxcompiler.so", RTLD_NOW | RTLD_LOCAL);
    auto create = m ? reinterpret_cast<DxcCreateInstanceProc>(dlsym(m, "DxcCreateInstance")) : nullptr;
    if (!create) {
        const char* reason = dlerror();
        LOGE("libdxcompiler.so startup failed: %s", reason ? reason : "missing DxcCreateInstance");
    }
#endif
    return create;
}

// one per thread: a compiler is not safe to share
IDxcCompiler3* ThreadCompiler() {
    static DxcCreateInstanceProc create = LoadDxc();
    thread_local ComPtr<IDxcCompiler3> compiler;
    if (!compiler && create) create(CLSID_DxcCompiler, IID_PPV_ARGS(&compiler));
    return compiler.Get();
}

bool Compile(const std::string& hlsl, const wchar_t* profile, std::vector<uint8_t>& dxil) {
    IDxcCompiler3* compiler = ThreadCompiler();
    if (!compiler) return false;
    DxcBuffer src{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    // IEEE strict: no fused or reordered math, so the same microcode rounds the same in every shader, as on the console
    const wchar_t* args[] = {L"-E", L"main", L"-T", profile, L"-HV", L"2021", L"-O3", L"-Gis", L"-Qstrip_debug",
                             L"-Qstrip_reflect"};
    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&src, args, UINT32(std::size(args)), nullptr, IID_PPV_ARGS(&result)))) {
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobUtf8> err;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr);
        LOGE("shader compile failed: %s", err && err->GetStringLength() ? err->GetStringPointer() : "?");
        return false;
    }
    ComPtr<IDxcBlob> obj;
    result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr);
    if (!obj) return false;
    auto* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    dxil.assign(p, p + obj->GetBufferSize());
    return true;
}

// SPIR-V for Vulkan 1.3 with the cbuffers laid out as Direct3D's, SV_Position.w as Direct3D's in pixel shaders, and
// each register kind shifted to where kSpirv* bindings put it
bool CompileSpirv(const std::string& hlsl, const wchar_t* profile, std::vector<uint8_t>& spirv) {
    IDxcCompiler3* compiler = ThreadCompiler();
    if (!compiler) return false;
    DxcBuffer src{hlsl.data(), hlsl.size(), DXC_CP_UTF8};
    std::wstring pass_t = std::to_wstring(kSpirvPassTexture);
    std::wstring pass_s = std::to_wstring(kSpirvPassSampler);
    std::wstring pass_u = std::to_wstring(kSpirvPassStorage);
    std::wstring stage_s = std::to_wstring(kSpirvSamplerBinding);
    const wchar_t* args[] = {L"-spirv", L"-E", L"main", L"-T", profile, L"-HV", L"2021", L"-O3", L"-Gis",
                             L"-fspv-target-env=vulkan1.3", L"-fvk-use-dx-layout", L"-fvk-use-dx-position-w",
                             L"-fvk-t-shift", pass_t.c_str(), L"0", L"-fvk-s-shift", pass_s.c_str(), L"0",
                             L"-fvk-u-shift", pass_u.c_str(), L"0", L"-fvk-s-shift", stage_s.c_str(), L"1",
                             L"-fvk-s-shift", stage_s.c_str(), L"2", L"-fvk-s-shift", stage_s.c_str(), L"3"};
    ComPtr<IDxcResult> result;
    if (FAILED(compiler->Compile(&src, args, UINT32(std::size(args)), nullptr, IID_PPV_ARGS(&result)))) {
        return false;
    }
    HRESULT status = E_FAIL;
    result->GetStatus(&status);
    if (FAILED(status)) {
        ComPtr<IDxcBlobUtf8> err;
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&err), nullptr);
        LOGE("shader compile failed: %s", err && err->GetStringLength() ? err->GetStringPointer() : "?");
        return false;
    }
    ComPtr<IDxcBlob> obj;
    result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&obj), nullptr);
    if (!obj) return false;
    auto* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    spirv.assign(p, p + obj->GetBufferSize());
    return true;
}

// FXC at shader model 5 and its default optimization, as level 3 takes far longer on the translated shaders; IEEE
// strict as DXC's -Gis
bool CompileFxc(const std::string& hlsl, const wchar_t* profile, std::vector<uint8_t>& dxbc) {
#ifdef _WIN32
    using CompileProc = decltype(&D3DCompile);
    static const auto compile = [] {
        HMODULE module = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? reinterpret_cast<CompileProc>(GetProcAddress(module, "D3DCompile")) : nullptr;
    }();
    if (!compile) { LOGE("d3dcompiler_47.dll unavailable"); return false; }
    char target[16] = {};
    for (size_t i = 0; i + 1 < std::size(target) && profile[i]; i++) target[i] = char(profile[i]);
    UINT flags = D3DCOMPILE_IEEE_STRICTNESS;
    ComPtr<ID3DBlob> obj;
    ComPtr<ID3DBlob> err;
    HRESULT hr = compile(hlsl.data(), hlsl.size(), nullptr, nullptr, nullptr, "main", target, flags, 0, &obj, &err);
    if (FAILED(hr) || !obj) {
        LOGE("shader compile failed: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    auto* p = static_cast<const uint8_t*>(obj->GetBufferPointer());
    dxbc.assign(p, p + obj->GetBufferSize());
    return true;
#else
    LOGE("DXBC compilation is only available on Windows");
    return false;
#endif
}

uint64_t KeyOf(const std::string& hlsl, const wchar_t* profile) {
    uint64_t key = Hash64(hlsl.data(), hlsl.size(), kCacheVersion);
#ifdef _WIN32
    return Hash64(profile, wcslen(profile) * sizeof(wchar_t), key);
#else
    // Shader profiles are ASCII. Retain the Windows UTF-16LE cache key on Linux,
    // where wchar_t is 32 bits, without changing the compiler's native API strings.
    std::vector<uint8_t> utf16;
    for (; *profile; ++profile) { utf16.push_back(uint8_t(*profile)); utf16.push_back(uint8_t(*profile >> 8)); }
    return Hash64(utf16.data(), utf16.size(), key);
#endif
}

uint64_t CheckOf(const std::string& hlsl) { return Hash64(hlsl.data(), hlsl.size(), kCheckSeed); }

bool ReadAll(CacheFile h, std::vector<uint8_t>& out) {
#ifdef _WIN32
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(h, &size) || uint64_t(size.QuadPart) > kMaxShaderFile) return false;
    out.resize(size_t(size.QuadPart));
    DWORD read = 0;
    return out.empty() || (ReadFile(h, out.data(), DWORD(out.size()), &read, nullptr) && read == out.size());
#else
    struct stat st{};
    if (fstat(h, &st) || st.st_size < 0 || uint64_t(st.st_size) > kMaxShaderFile) return false;
    out.resize(size_t(st.st_size));
    for (size_t at = 0; at < out.size();) {
        const ssize_t n = pread(h, out.data() + at, out.size() - at, off_t(at));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        at += size_t(n);
    }
    return true;
#endif
}

// one write at the end of the file, whole, whatever another process appends meanwhile
void Append(CacheFile h, const void* p, size_t n) {
#ifdef _WIN32
    OVERLAPPED at{};
    at.Offset = at.OffsetHigh = 0xFFFFFFFF;
    DWORD done = 0;
    WriteFile(h, p, DWORD(n), &done, &at);
#else
    if (flock(h, LOCK_EX)) return;
    const auto* bytes = static_cast<const uint8_t*>(p);
    for (size_t at = 0; at < n;) {
        const ssize_t done = write(h, bytes + at, n - at);
        if (done < 0 && errno == EINTR) continue;
        if (done <= 0) break;
        at += size_t(done);
    }
    flock(h, LOCK_UN);
#endif
}

// the good records of s.data indexed; where they end, 0 without a valid header
size_t Index(Shaders& s) {
    FileHeader want{kShaderMagic[size_t(s.target)], uint32_t(kCacheVersion)};
    if (s.data.size() < sizeof(want) || std::memcmp(s.data.data(), &want, sizeof(want)) != 0) return 0;
    size_t good = sizeof(want);
    while (s.data.size() - good >= sizeof(Record)) {
        Record r;
        std::memcpy(&r, s.data.data() + good, sizeof(r));
        size_t at = good + sizeof(r);
        if (r.size > s.data.size() - at || uint32_t(Hash64(s.data.data() + at, r.size)) != r.sum) break;
        s.index[r.key] = {r.check, at, r.size};
        good = at + r.size;
    }
    return good;
}

// under s.lock, at the first look
void Open(Shaders& s) {
    s.opened = true;
    std::filesystem::path path = app::ExeDir() / "cache" / kShaderFiles[size_t(s.target)];
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
#ifdef _WIN32
    s.file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                         OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (s.file == INVALID_HANDLE_VALUE) {
        LOGE("shader cache: %s cannot be opened (%lu)", path.string().c_str(), GetLastError());
        return;
    }
#else
    s.file = open(path.c_str(), O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (s.file == kInvalidFile || flock(s.file, LOCK_EX)) {
        LOGE("shader cache: %s cannot be opened (%d)", path.string().c_str(), errno);
        if (s.file != kInvalidFile) close(s.file);
        s.file = kInvalidFile;
        return;
    }
#endif
    size_t good = ReadAll(s.file, s.data) ? Index(s) : 0;
    if (good < s.data.size() || !good) {
#ifdef _WIN32
        LARGE_INTEGER end;
        end.QuadPart = LONGLONG(good);
        SetFilePointerEx(s.file, end, nullptr, FILE_BEGIN);
        SetEndOfFile(s.file);
#else
        if (ftruncate(s.file, off_t(good))) {
            LOGE("shader cache: truncation failed (%d)", errno);
            flock(s.file, LOCK_UN); close(s.file); s.file = kInvalidFile;
            return;
        }
#endif
        s.data.resize(good);
    }
    if (!good) {
        s.index.clear();
        FileHeader fh{kShaderMagic[size_t(s.target)], uint32_t(kCacheVersion)};
        Append(s.file, &fh, sizeof(fh));
    }
#ifndef _WIN32
    flock(s.file, LOCK_UN);
#endif
    LOGR("shader cache: %zu shaders, %.1f MB", s.index.size(), good / 1048576.0);
}

void Add(ShaderTarget target, uint64_t key, uint64_t check, const std::vector<uint8_t>& dxil) {
    Record r{key, check, uint32_t(dxil.size()), uint32_t(Hash64(dxil.data(), dxil.size()))};
    Shaders& s = S(target);
    std::lock_guard lock(s.lock);
    size_t at = s.data.size();
    s.data.resize(at + sizeof(r) + r.size);
    std::memcpy(&s.data[at], &r, sizeof(r));
    std::memcpy(&s.data[at + sizeof(r)], dxil.data(), r.size);
    s.index[key] = {check, at + sizeof(r), r.size};
    if (s.file != kInvalidFile) Append(s.file, &s.data[at], sizeof(r) + r.size);
}

void Run() {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"shader build");
    // the game's threads come first: builds only take what they leave
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
    pthread_setname_np(pthread_self(), "shader build");
#endif
    Pool& p = P();
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock lock(p.lock);
            p.wake.wait(lock, [&] { return !p.jobs.empty(); });
            job = std::move(p.jobs.front());
            p.jobs.pop_front();
        }
        job();
    }
}

}  // namespace

uint64_t Hash64(const void* data, size_t n, uint64_t seed) {
    constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
    auto* p = static_cast<const uint8_t*>(data);
    uint64_t h = seed ^ (n * kMul);
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t v;
        std::memcpy(&v, p + i, 8);
        h = (h ^ v) * kMul;
        h ^= h >> 29;
    }
    uint64_t tail = 0;
    std::memcpy(&tail, p + i, n - i);
    h = (h ^ tail) * kMul;
    return h ^ (h >> 32);
}

bool FindHlsl(const std::string& hlsl, const wchar_t* profile, std::vector<uint8_t>& dxil, ShaderTarget target) {
    dxil.clear();
    if (size_t(target) >= kShaderTargets) return false;
    uint64_t key = KeyOf(hlsl, profile);
    uint64_t check = CheckOf(hlsl);
    Shaders& s = S(target);
    std::lock_guard lock(s.lock);
    if (!s.opened) Open(s);
    auto it = s.index.find(key);
    if (it == s.index.end() || it->second.check != check) return false;
    const uint8_t* p = s.data.data() + it->second.offset;
    dxil.assign(p, p + it->second.size);
    return true;
}

bool CompileHlsl(const std::string& hlsl, const wchar_t* profile, std::vector<uint8_t>& dxil, ShaderTarget target) {
    dxil.clear();
    if (size_t(target) >= kShaderTargets) return false;
    if (FindHlsl(hlsl, profile, dxil, target)) return true;
    bool made = target == ShaderTarget::Dxbc ? CompileFxc(hlsl, profile, dxil)
              : target == ShaderTarget::Spirv ? CompileSpirv(hlsl, profile, dxil)
              : Compile(hlsl, profile, dxil);
    if (!made) return false;
    Add(target, KeyOf(hlsl, profile), CheckOf(hlsl), dxil);
    return true;
}

bool FlushShaderCache(size_t& entries, std::string& error, ShaderTarget target) {
    entries = 0;
    error.clear();
    if (size_t(target) >= kShaderTargets) { error = "Invalid shader target"; return false; }
    Shaders& s = S(target);
    std::lock_guard lock(s.lock);
    entries = 0;
    if (!s.opened) Open(s);
    Shaders disk;
    disk.target = target;
#ifdef _WIN32
    LARGE_INTEGER start{};
    if (s.file == INVALID_HANDLE_VALUE || !FlushFileBuffers(s.file) ||
        !SetFilePointerEx(s.file, start, nullptr, FILE_BEGIN) || !ReadAll(s.file, disk.data)) {
        error = "Could not flush/read shader cache (Windows error " + std::to_string(GetLastError()) + ")";
        return false;
    }
#else
    if (s.file == kInvalidFile || fsync(s.file) || !ReadAll(s.file, disk.data)) {
        error = "Could not flush/read shader cache (errno " + std::to_string(errno) + ")";
        return false;
    }
#endif
    const size_t good = Index(disk);
    if (!good || good != disk.data.size() || disk.index.size() != s.index.size()) {
        error = "Shader cache did not persist all compiled results";
        return false;
    }
    for (const auto& [key, value] : s.index) {
        const auto it = disk.index.find(key);
        if (it == disk.index.end() || it->second.check != value.check || it->second.size != value.size ||
            std::memcmp(disk.data.data() + it->second.offset, s.data.data() + value.offset, value.size)) {
            error = "Shader cache verification failed";
            return false;
        }
    }
    entries = disk.index.size();
    return true;
}

bool VerifyShaderCaches() {
    size_t entries;
    std::string error;
    if (!FlushShaderCache(entries, error, ShaderTarget::Spirv) || !entries) {
        LOGE("%s", error.empty() ? "No Vulkan shaders prepared" : error.c_str());
        return false;
    }
    std::printf("Verified %zu cached Vulkan shaders.\n", entries);
    return true;
}

void Post(std::function<void()> job, bool first) {
    Pool& p = P();
    {
        std::lock_guard lock(p.lock);
        if (first) p.jobs.push_front(std::move(job));
        else p.jobs.push_back(std::move(job));
        if (!p.started) {
            p.started = true;
            // the title's threads, the render thread and audio keep theirs
            int n = std::clamp(int(std::thread::hardware_concurrency()) / 2 - 2, 1, 6);
            for (int i = 0; i < n; i++) std::thread(Run).detach();
            LOGR("shader build threads: %d", n);
        }
    }
    p.wake.notify_one();
}

}  // namespace gpu
