#include "kernel/memory.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <array>
#include <istream>
#include <map>
#include <mutex>
#include <ostream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "core/log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace mem {

static uint8_t* g_base = nullptr;
static std::recursive_mutex g_lock;
static bool g_snapshot_tracking = false; // under g_lock, enables invalidation on physical release

constexpr uint64_t kSpace = 1ull << 32;
// a displacement reaches 32 KB past either end of the space, where the console's 32 bit address wraps: below it the
// 4 KB window's last 64 KB show again, above it the first 64 KB stay without access as the allocators never use them
constexpr uint64_t kEdge = kLargePage;
static_assert(kVirtualBase >= kEdge);
constexpr uint32_t k16mbPage = 0x1000000;

// NTSTATUS results
constexpr uint32_t kStatusInvalidParameter = 0xC000000D;
constexpr uint32_t kStatusNoMemory = 0xC0000017;
constexpr uint32_t kStatusConflictingAddresses = 0xC0000018;
constexpr uint32_t kStatusNotCommitted = 0xC000002D;
constexpr uint32_t kStatusMemoryNotAllocated = 0xC00000A0;

uint8_t* Base() { return g_base; }

bool InPhysical(uint32_t va) { return va >= kPhysical64k; }

#ifdef _WIN32
// the last size bytes of the 4 KB window at w: it shows physical memory one page up, its last page wrapping to page 0;
// a view at a page offset needs a placeholder
static bool MapWindowEnd(uint8_t* w, uint64_t size, HANDLE ram) {
    HMODULE kernel = GetModuleHandleW(L"kernelbase.dll");
    auto alloc2 = reinterpret_cast<decltype(&VirtualAlloc2)>(GetProcAddress(kernel, "VirtualAlloc2"));
    auto map3 = reinterpret_cast<decltype(&MapViewOfFile3)>(GetProcAddress(kernel, "MapViewOfFile3"));
    if (!alloc2 || !map3) return false;
    HANDLE self = GetCurrentProcess();
    uint8_t* last = w + size - kPage;
    if (!alloc2(self, w, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0)) return false;
    if (!VirtualFree(w, size - kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
        VirtualFree(w, 0, MEM_RELEASE);
        return false;
    }
    uint64_t first = kPhysicalSize - size + kPage;
    const bool first_mapped = map3(ram, self, w, first, size - kPage, MEM_REPLACE_PLACEHOLDER,
                                    PAGE_READWRITE, nullptr, 0) != nullptr;
    const bool last_mapped = first_mapped && map3(ram, self, last, 0, kPage, MEM_REPLACE_PLACEHOLDER,
                                                 PAGE_READWRITE, nullptr, 0) != nullptr;
    if (last_mapped) return true;
    if (first_mapped) UnmapViewOfFile(w); else VirtualFree(w, 0, MEM_RELEASE);
    VirtualFree(last, 0, MEM_RELEASE);
    return false;
}

static bool MapSpace(uint8_t* b, HANDLE ram) {
    if (!ram || VirtualAlloc(b, kPhysical64k, MEM_RESERVE, PAGE_NOACCESS) != b) return false;
    const bool a = MapViewOfFileEx(ram, FILE_MAP_ALL_ACCESS, 0, 0, kPhysicalSize, b + kPhysical64k) != nullptr;
    const bool c = a && MapViewOfFileEx(ram, FILE_MAP_ALL_ACCESS, 0, 0, kPhysicalSize, b + kPhysical16m) != nullptr;
    const bool edge = c && VirtualAlloc(b + kSpace, kEdge, MEM_RESERVE, PAGE_NOACCESS) != nullptr;
    const bool e = edge && MapWindowEnd(b + kPhysical4k, kPhysicalSize, ram);
    if (e && MapWindowEnd(b - kEdge, kEdge, ram)) return true;
    // A failed fixed-address attempt must never release a region it did not acquire.
    if (e) { UnmapViewOfFile(b + kPhysical4k); UnmapViewOfFile(b + kSpace - kPage); }
    if (edge) VirtualFree(b + kSpace, 0, MEM_RELEASE);
    if (c) UnmapViewOfFile(b + kPhysical16m);
    if (a) UnmapViewOfFile(b + kPhysical64k);
    VirtualFree(b, 0, MEM_RELEASE);
    return false;
}

static void UnmapSpace(uint8_t* b) {
    VirtualFree(b, 0, MEM_RELEASE);
    VirtualFree(b + kSpace, 0, MEM_RELEASE);
    for (uint32_t w : {kPhysical64k, kPhysical16m}) UnmapViewOfFile(b + w);
    // Only completed mappings reach this path; failed construction cleans its owned pieces.
    for (uint8_t* p : {b + kPhysical4k, b + kPhysical4k + kPhysicalSize - kPage, b - kEdge, b - kPage}) {
        UnmapViewOfFile(p);
    }
}

// physical memory is committed as it is handed out, through the 64 KB window, which shows it at its own address
static bool CommitPhysical(uint32_t pa, uint32_t size) {
    return VirtualAlloc(g_base + kPhysical64k + pa, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

static uint8_t* Reserve() {
    HANDLE ram = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE, 0, kPhysicalSize,
                                    nullptr);
    if (!ram) return nullptr;
    // a fixed base keeps crash dumps comparable between runs
    for (uint64_t hint : {0x100000000ull, 0x200000000ull, 0x300000000ull, 0ull}) {
        void* want = hint ? reinterpret_cast<void*>(hint - kEdge) : nullptr;
        void* p = VirtualAlloc(want, kSpace + 2 * kEdge, MEM_RESERVE, PAGE_NOACCESS);
        if (!p) continue;
        VirtualFree(p, 0, MEM_RELEASE);
        auto* b = static_cast<uint8_t*>(p) + kEdge;
        if (MapSpace(b, ram)) {
            CloseHandle(ram);  // mapped views retain the section until UnmapSpace
            return b;
        }
    }
    CloseHandle(ram);
    return nullptr;
}
#else
static bool CommitPhysical(uint32_t, uint32_t) { return true; }

static void UnmapSpace(uint8_t* b) { munmap(b - kEdge, kSpace + 2 * kEdge); }

static uint8_t* Reserve() {
    void* p = mmap(reinterpret_cast<void*>(0x100000000ull - kEdge), kSpace + 2 * kEdge, PROT_NONE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) return nullptr;
    auto* b = static_cast<uint8_t*>(p) + kEdge;
    int fd = memfd_create("ram", 0);
    if (fd < 0 || ftruncate(fd, kPhysicalSize)) {
        if (fd >= 0) close(fd);
        UnmapSpace(b);
        return nullptr;
    }
    // address, size, physical offset: the 4 KB window one page up, its last page wrapping to page 0, and its last
    // 64 KB again below the space
    const int64_t views[][3] = {{kPhysical64k, kPhysicalSize, 0},
                                {kPhysical16m, kPhysicalSize, 0},
                                {kPhysical4k, kPhysicalSize - kPage, kPage},
                                {kPhysical4k + kPhysicalSize - kPage, kPage, 0},
                                {-int64_t(kEdge), kEdge - kPage, kPhysicalSize - kEdge + kPage},
                                {-int64_t(kPage), kPage, 0}};
    for (const auto& v : views) {
        void* at = mmap(b + v[0], size_t(v[1]), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, off_t(v[2]));
        if (at == MAP_FAILED) {
            close(fd);
            UnmapSpace(b);
            return nullptr;
        }
    }
    close(fd);
    return b;
}
#endif

#ifdef _WIN32
static LONG CALLBACK OnWatchedWrite(EXCEPTION_POINTERS* e);
static bool g_watch_handler_ready = false;
static void ForgetVirtualPages(uint32_t first, uint64_t end) noexcept;
#endif

bool Init() {
    g_base = Reserve();
    if (!g_base) {
        LOGE("memory: could not reserve the 4 GB guest space");
        return false;
    }
#ifdef _WIN32
    g_watch_handler_ready = AddVectoredExceptionHandler(1, OnWatchedWrite) != nullptr;
#endif
    LOGR("memory: guest space at %p", static_cast<void*>(g_base));
    return true;
}

// commit maps, one byte per 4 KB page: the virtual space below the windows, and physical memory
static std::vector<uint8_t> g_committed(kPhysical64k / kPage, 0);
static std::vector<uint8_t> g_physical_committed(kPhysicalSize / kPage, 0);

bool Commit(uint32_t va, uint32_t size) {
    if (!size || InPhysical(va)) return true;
    uint32_t first = va & ~(kPage - 1);
    uint64_t end = (uint64_t(va) + size + kPage - 1) & ~uint64_t(kPage - 1);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
#ifdef _WIN32
    ForgetVirtualPages(first, end);
    bool ok = VirtualAlloc(g_base + first, size_t(end - first), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
    bool ok = mprotect(g_base + first, size_t(end - first), PROT_READ | PROT_WRITE) == 0;
#endif
    if (!ok) {
        LOGE("memory: commit %08X+%X failed", first, uint32_t(end - first));
        return false;
    }
    for (uint64_t p = first; p < end; p += kPage) g_committed[size_t(p >> 12)] = 1;
    return true;
}

void Decommit(uint32_t va, uint32_t size) {
    if (InPhysical(va)) return;
    uint32_t first = va & ~(kPage - 1);
    uint64_t end = (uint64_t(va) + size + kPage - 1) & ~uint64_t(kPage - 1);
    std::lock_guard<std::recursive_mutex> lock(g_lock);
#ifdef _WIN32
    ForgetVirtualPages(first, end);
    VirtualFree(g_base + first, size_t(end - first), MEM_DECOMMIT);
#else
    madvise(g_base + first, size_t(end - first), MADV_DONTNEED);
    mprotect(g_base + first, size_t(end - first), PROT_NONE);
#endif
    for (uint64_t p = first; p < end; p += kPage) g_committed[size_t(p >> 12)] = 0;
}

bool IsCommitted(uint32_t va) {
    if (InPhysical(va)) return g_physical_committed[PhysicalFromVirtual(va) >> 12] != 0;
    return g_committed[va >> 12] != 0;
}

// first fit allocator over a guest range
class Ranges {
    friend struct RamImage;
public:
    void Init(uint32_t start, uint32_t size) { free_[start] = size; }

    // carves a fixed range out of the free list
    void Remove(uint32_t start, uint32_t size) {
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            uint64_t fs = it->first;
            uint64_t fe = fs + it->second;
            if (start < fs || uint64_t(start) + size > fe) continue;
            free_.erase(it);
            if (start > fs) free_[uint32_t(fs)] = uint32_t(start - fs);
            if (uint64_t(start) + size < fe) free_[start + size] = uint32_t(fe - start - size);
            return;
        }
    }

    uint32_t Alloc(uint32_t size, uint32_t align, uint32_t lo, uint32_t hi, bool top_down) {
        if (!align) align = 1;
        if (top_down) return AllocTop(size, align, lo, hi);
        for (auto& [fs, fz] : free_) {
            uint64_t a = std::max<uint64_t>(fs, lo);
            a = (a + align - 1) & ~uint64_t(align - 1);
            if (a + size <= uint64_t(fs) + fz && a + size - 1 <= hi) {
                Take(uint32_t(a), size);
                return uint32_t(a);
            }
        }
        return 0;
    }

    bool IsFree(uint32_t start, uint32_t size) const {
        auto it = free_.upper_bound(start);
        if (it == free_.begin()) return false;
        --it;
        return uint64_t(start) + size <= uint64_t(it->first) + it->second;
    }

    bool Free(uint32_t a, uint32_t* size_out = nullptr) {
        auto it = used_.find(a);
        if (it == used_.end()) return false;
        uint32_t size = it->second;
        used_bytes_ -= size;
        used_.erase(it);
        if (size_out) *size_out = size;
        Release(a, size);
        return true;
    }

    void Release(uint32_t a, uint32_t size) {
        auto n = free_.emplace(a, size).first;
        auto next = std::next(n);
        if (next != free_.end() && n->first + n->second == next->first) {
            n->second += next->second;
            free_.erase(next);
        }
        if (n == free_.begin()) return;
        auto prev = std::prev(n);
        if (prev->first + prev->second == n->first) {
            prev->second += n->second;
            free_.erase(n);
        }
    }

    void Forget(uint32_t a) {
        auto it = used_.find(a);
        if (it == used_.end()) return;
        used_bytes_ -= it->second;
        used_.erase(it);
    }

    uint32_t SizeOf(uint32_t a) const {
        auto it = used_.find(a);
        return it == used_.end() ? 0 : it->second;
    }

    uint64_t Used() const { return used_bytes_; }

    bool ContainsAllocation(uint32_t at, uint32_t size) const {
        auto it = used_.upper_bound(at);
        if (it == used_.begin()) return false;
        --it;
        return uint64_t(at) + size <= uint64_t(it->first) + it->second;
    }

private:
    uint32_t AllocTop(uint32_t size, uint32_t align, uint32_t lo, uint32_t hi) {
        for (auto it = free_.rbegin(); it != free_.rend(); ++it) {
            uint64_t fs = it->first;
            uint64_t e = std::min<uint64_t>(fs + it->second, uint64_t(hi) + 1);
            if (e < size) continue;
            uint64_t a = (e - size) & ~uint64_t(align - 1);
            if (a < fs || a < lo) continue;
            Take(uint32_t(a), size);
            return uint32_t(a);
        }
        return 0;
    }

    void Take(uint32_t a, uint32_t size) {
        Remove(a, size);
        uint32_t& used = used_[a];
        used_bytes_ -= used;
        used = size;
        used_bytes_ += size;
    }

    std::map<uint32_t, uint32_t> free_;
    std::map<uint32_t, uint32_t> used_;
    uint64_t used_bytes_ = 0;  // used_'s sizes summed
};

static Ranges g_physical;  // physical addresses
static Ranges g_system;
static Ranges g_stacks;
static Ranges g_virtual;
static Ranges g_large;
static std::map<uint32_t, uint32_t> g_stack_tops;
static bool g_ranges_ready = false;

struct Reservation {
    uint32_t size;
    uint32_t protect;
    std::vector<uint8_t> commit;  // per page
    std::vector<uint8_t> access;  // empty until the first NtProtectVirtualMemory
    uint32_t Access(uint32_t page) const {
        return access.empty() || !access[page] ? protect : access[page];
    }
};
static std::map<uint32_t, Reservation> g_reserved;
static uint64_t g_committed_pages = 0;  // reservation commit flags summed, under g_lock

static void MarkCommitted(Reservation& r, uint32_t start, uint32_t first, uint32_t end, uint8_t on) {
    for (uint32_t p = first; p < end; p += kPage) {
        uint8_t& c = r.commit[(p - start) / kPage];
        g_committed_pages += on;
        g_committed_pages -= c;
        c = on;
        if (!on && !r.access.empty()) r.access[(p - start) / kPage] = 0;
    }
}

static Reservation& ReplaceReservation(uint32_t base, uint32_t size, uint32_t protect) {
    Reservation next{size, protect, std::vector<uint8_t>(size / kPage, 0)};
    Reservation& r = g_reserved[base];
    // Replacing an image/reservation must remove its old flags before installing the new ones.
    for (uint8_t c : r.commit) g_committed_pages -= c;
    r = std::move(next);
    return r;
}

static void EnsureRanges() {
    if (g_ranges_ready) return;
    g_ranges_ready = true;
    // physical address 0 stays out: 0 is the allocators' failure
    g_physical.Init(kLargePage, kPhysicalSize - kLargePage);
    g_system.Init(kSystemBase, kSystemEnd - kSystemBase);
    g_stacks.Init(kStackBase, kStackEnd - kStackBase);
    g_virtual.Init(kVirtualBase, kVirtualEnd - kVirtualBase);
    g_large.Init(kLargeBase, kLargeEnd - kLargeBase);
    Commit(kKernelDataBase, kKernelDataSize);
}

static Ranges& SpaceOf(uint32_t va) { return va >= kLargeBase ? g_large : g_virtual; }

// commits and decommits cover whole pages of the space they fall in
static uint32_t PageSize(uint32_t va) { return va >= kLargeBase ? kLargePage : kPage; }

void ReserveImage(uint32_t base, uint32_t size) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    uint32_t b = base & ~(kLargePage - 1);
    uint32_t e = (base + size + kLargePage - 1) & ~(kLargePage - 1);
    Reservation& r = ReplaceReservation(b, e - b, 4);  // 4 is PAGE_READWRITE
    MarkCommitted(r, b, b, e, 1);
    Commit(b, e - b);
}

static Reservation* FindReservation(uint32_t addr, uint32_t* start) {
    auto it = g_reserved.upper_bound(addr);
    if (it == g_reserved.begin()) return nullptr;
    --it;
    if (addr >= it->first + it->second.size) return nullptr;
    *start = it->first;
    return &it->second;
}

static uint32_t ReserveVirtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect) {
    uint32_t a = base & ~(kLargePage - 1);
    uint32_t sz = ((base + size + kLargePage - 1) & ~(kLargePage - 1)) - a;
    if (base) {
        Ranges& space = SpaceOf(a);
        if (!space.IsFree(a, sz)) return kStatusConflictingAddresses;
        space.Remove(a, sz);
    } else {
        Ranges& space = type & kMemLargePages ? g_large : g_virtual;
        uint32_t lo = type & kMemLargePages ? kLargeBase : kVirtualBase;
        uint32_t hi = type & kMemLargePages ? kLargeEnd - 1 : kVirtualEnd - 1;
        a = space.Alloc(sz, kLargePage, lo, hi, type & kMemTopDown);
        if (!a) return kStatusNoMemory;
        space.Forget(a);
    }
    ReplaceReservation(a, sz, protect);
    base = a;
    size = sz;
    return 0;
}

static uint32_t CommitVirtual(uint32_t& base, uint32_t& size) {
    uint32_t start;
    Reservation* r = FindReservation(base, &start);
    if (!r) return kStatusNotCommitted;
    uint32_t page = PageSize(base);
    uint32_t first = base & ~(page - 1);
    uint32_t end = (base + size + page - 1) & ~(page - 1);
    if (end > start + r->size) return kStatusConflictingAddresses;
    if (!Commit(first, end - first)) return kStatusNoMemory;
    MarkCommitted(*r, start, first, end, 1);
    base = first;
    size = end - first;
    return 0;
}

uint32_t AllocateVirtual(uint32_t& base, uint32_t& size, uint32_t type, uint32_t protect) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    if (!size) return kStatusInvalidParameter;
    bool commit = type & kMemCommit;
    bool reserve = (type & kMemReserve) || (!base && commit);
    if (reserve && base >= kLargeEnd) return kStatusInvalidParameter;
    if (reserve)
        if (uint32_t status = ReserveVirtual(base, size, type, protect)) return status;
    if (commit) return CommitVirtual(base, size);
    return 0;
}

uint32_t FreeVirtual(uint32_t& base, uint32_t& size, uint32_t type) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t start;
    Reservation* r = FindReservation(base, &start);
    if (!r) return kStatusMemoryNotAllocated;
    if (type & kMemRelease) {
        uint32_t sz = r->size;
        Decommit(start, sz);
        MarkCommitted(*r, start, start, start + sz, 0);
        g_reserved.erase(start);
        SpaceOf(start).Release(start, sz);
        base = start;
        size = sz;
        return 0;
    }
    uint32_t page = PageSize(base);
    uint32_t first = base & ~(page - 1);
    uint32_t end = start + r->size;
    if (size) end = (base + size + page - 1) & ~(page - 1);
    Decommit(first, end - first);
    MarkCommitted(*r, start, first, end, 0);
    base = first;
    size = end - first;
    return 0;
}

uint32_t ProtectVirtual(uint32_t& base, uint32_t& size, uint32_t protect, uint32_t& previous) {
    constexpr uint32_t kDenied = 0xC0000022;
    if (!size || base < kVirtualBase || base >= kLargeEnd || size > kLargeEnd - base)
        return kStatusInvalidParameter;
    if (protect & 0xF0) return kDenied;  // guest code never executes from host pages
    if (protect != 1 && protect != 2 && protect != 4) return kStatusInvalidParameter;
    std::lock_guard lock(g_lock);
    uint32_t start;
    auto* r = FindReservation(base, &start);
    if (!r) return kStatusMemoryNotAllocated;
    uint32_t page = PageSize(base);
    uint32_t first = base & ~(page - 1);
    uint32_t end = (base + size + page - 1) & ~(page - 1);
    if (end > start + r->size) return kStatusConflictingAddresses;
    uint32_t i = (first - start) / kPage, j = (end - start) / kPage;
    for (auto p = i; p < j; ++p)
        if (!r->commit[p]) return kStatusNotCommitted;
    if (r->access.empty()) r->access.resize(r->commit.size());
#ifdef _WIN32
    ForgetVirtualPages(first, end);
    DWORD old;
    if (!VirtualProtect(g_base + first, end - first, protect, &old)) return kDenied;
#else
    int flags = protect == 1 ? PROT_NONE : protect == 2 ? PROT_READ : PROT_READ | PROT_WRITE;
    if (mprotect(g_base + first, end - first, flags)) return kDenied;
#endif
    previous = r->Access(i);
    std::fill(r->access.begin() + i, r->access.begin() + j, protect == r->protect ? 0 : uint8_t(protect));
    base = first;
    size = end - first;
    return 0;
}

static uint32_t SpaceEnd(uint32_t addr) { return addr >= kLargeBase ? kLargeEnd : kVirtualEnd; }

bool QueryVirtual(uint32_t addr, RegionInfo& out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::memset(&out, 0, sizeof(out));
    uint32_t start;
    Reservation* r = FindReservation(addr, &start);
    if (!r) {
        out.base = addr & ~(kPage - 1);
        auto it = g_reserved.upper_bound(addr);
        uint32_t next = it == g_reserved.end() ? SpaceEnd(addr) : std::min(it->first, SpaceEnd(addr));
        out.size = next > out.base ? next - out.base : kPage;
        out.state = 0x10000;  // MEM_FREE
        out.protect = 1;      // PAGE_NOACCESS
        return addr < kLargeEnd;
    }
    uint32_t page = (addr - start) / kPage;
    uint8_t c = r->commit[page];
    uint32_t n = page;
    while (n < r->commit.size() && r->commit[n] == c && r->Access(n) == r->Access(page)) n++;
    out.base = start + page * kPage;
    out.alloc_base = start;
    out.alloc_protect = r->protect;
    out.size = (n - page) * kPage;
    out.state = c ? kMemCommit : kMemReserve;
    out.protect = c ? r->Access(page) : 0;
    out.type = 0x20000;  // MEM_PRIVATE
    return true;
}

// the page size a physical allocation's protect flags ask for, and the window that page size shows in
static uint32_t PhysicalPage(uint32_t protect) {
    if (protect & kMem16mbPages) return k16mbPage;
    if (protect & kMemLargePages) return kLargePage;
    return kPage;
}

// physical pa in the window of a page size; the 4 KB window shows it one page lower
static uint32_t WindowAddress(uint32_t page, uint32_t pa) {
    if (page == k16mbPage) return kPhysical16m + pa;
    if (page == kLargePage) return kPhysical64k + pa;
    return kPhysical4k + pa - kPage;
}

uint32_t AllocPhysical(uint32_t size, uint32_t protect, uint32_t lowest, uint32_t highest, uint32_t align) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    uint32_t page = PhysicalPage(protect);
    size = std::max((size + page - 1) & ~(page - 1), page);
    align = std::max(align, page);
    uint32_t hi = std::min(highest, kPhysicalSize - 1);
    // highest fit first: low memory stays free for requests limited to it
    uint32_t pa = g_physical.Alloc(size, align, lowest, hi, true);
    // committing again would reset a watched page's protection behind the watch
    if (pa) Unwatch(VirtualFromPhysical(pa), size);
    if (!pa || !CommitPhysical(pa, size)) {
        LOGE("memory: physical allocation of %X bytes failed (%X..%X align %X), %llu KB in use", size, lowest,
             highest, align, (unsigned long long)(g_physical.Used() >> 10));
        if (pa) g_physical.Free(pa);
        return 0;
    }
    for (uint32_t p = pa; p < pa + size; p += kPage) g_physical_committed[p >> 12] = 1;
    uint32_t va = WindowAddress(page, pa);
    std::memset(g_base + va, 0, size);
    return va;
}

void FreePhysical(uint32_t va) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (InPhysical(va)) {
        const uint32_t pa = PhysicalFromVirtual(va);
        if (g_snapshot_tracking) Unwatch(VirtualFromPhysical(pa), g_physical.SizeOf(pa));
        g_physical.Free(pa);
    }
}

uint32_t AllocSystem(uint32_t size, uint32_t align) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    size = std::max((size + 15) & ~15u, 16u);
    uint32_t a = g_system.Alloc(size, std::max<uint32_t>(align, 16), kSystemBase, kSystemEnd - 1, false);
    if (!a) return 0;
    if (!Commit(a, size)) {
        g_system.Free(a);
        return 0;
    }
    std::memset(g_base + a, 0, size);
    return a;
}

void FreeSystem(uint32_t va) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_system.Free(va);
}

uint32_t AllocStack(uint32_t size) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    EnsureRanges();
    size = (size + kLargePage - 1) & ~(kLargePage - 1);
    // one uncommitted 64 KB guard below the stack
    uint32_t a = g_stacks.Alloc(size + kLargePage, kLargePage, kStackBase, kStackEnd - 1, false);
    if (!a) return 0;
    uint32_t bottom = a + kLargePage;
    Commit(bottom, size);
    g_stack_tops[bottom + size] = a;
    return bottom + size;
}

void FreeStack(uint32_t top) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_stack_tops.find(top);
    if (it == g_stack_tops.end()) return;
    uint32_t size;
    if (g_stacks.Free(it->second, &size)) Decommit(it->second, size);
    g_stack_tops.erase(it);
}

uint32_t AllocationSize(uint32_t va) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (InPhysical(va)) return g_physical.SizeOf(PhysicalFromVirtual(va));
    if (uint32_t s = g_system.SizeOf(va)) return s;
    uint32_t start;
    if (Reservation* r = FindReservation(va, &start)) return r->size - (va - start);
    return 0;
}

uint32_t PhysicalFromVirtual(uint32_t va) {
    if (va >= kPhysical4k) return (va + kPage) & (kPhysicalSize - 1);
    if (InPhysical(va)) return va & (kPhysicalSize - 1);
    return va;
}

uint32_t VirtualFromPhysical(uint32_t pa) { return kPhysical64k | (pa & (kPhysicalSize - 1)); }

// Write tracking

static std::mutex g_watch_lock;
static std::vector<uint8_t> g_watched(kPhysicalSize / kPage, 0);
static std::vector<std::atomic<uint32_t>> g_page_writes(kPhysicalSize / kPage);
static std::atomic<uint64_t> g_writes{0};

uint64_t Writes() { return g_writes.load(std::memory_order_acquire); }

uint64_t WriteSum(uint32_t pa, uint32_t size) {
    uint64_t sum = 0;
    uint64_t end = std::min<uint64_t>(uint64_t(pa) + size, kPhysicalSize);
    for (uint64_t p = pa / kPage; p < (end + kPage - 1) / kPage; p++) sum += g_page_writes[p].load();
    return sum;
}

#ifdef _WIN32
constexpr size_t kPhysicalPages = kPhysicalSize / kPage;
constexpr uint64_t kRetryTag = uint64_t{1} << 63;
static std::atomic<uint64_t> g_snapshot_epoch{1}, g_snapshot_faults{0}, g_snapshot_arms{0};
// 0 is unarmed. Positive epochs are certified closed in all views. The high
// bit on an open page delays geometry rearming after churn or a failed arm.
static std::array<std::atomic<uint64_t>, kPhysicalPages> g_snapshot_since{};
static std::array<bool, kPhysicalPages> g_geometry_armed{};
// A partially failed restore can still leave a read-only alias serviced by
// the original fault handler. Such a page may never certify equality.
static std::array<bool, kPhysicalPages> g_partial_protection{};

// Large-heap pages have one address and no physical aliases. Keep their
// ownership and write history separate from the texture/physical watchers.
struct VirtualSnapshot {
    std::atomic<uint64_t> since{};
    std::atomic<uint32_t> end{}; // exclusive end of the registered allocation
    bool closed = false; // under g_watch_lock, including a failed restore
};
static std::array<VirtualSnapshot, (kLargeEnd - kLargeBase) / kPage> g_virtual_snapshot{};
static std::atomic<bool> g_virtual_tracking{false};

static VirtualSnapshot& VirtualPage(uint32_t va) noexcept {
    return g_virtual_snapshot[(va - kLargeBase) / kPage];
}

void RegisterSnapshotRange(uint32_t va, uint32_t bytes) noexcept {
    if (!g_watch_handler_ready || va < kLargeBase || va >= kLargeEnd || va % kPage ||
        bytes < kPage || bytes > kLargeEnd - va) return;
    const uint32_t end = va + (bytes & ~(kPage - 1));
    std::lock_guard allocation(g_lock);
    std::lock_guard watch(g_watch_lock);
    for (auto at = va; at < end; at += kPage)
        if (!IsCommitted(at) || VirtualPage(at).end.load(std::memory_order_relaxed) || VirtualPage(at).closed) return;
    for (auto at = va; at < end; at += kPage) {
        VirtualPage(at).since.store(0, std::memory_order_release);
        VirtualPage(at).end.store(end, std::memory_order_release);
    }
    g_virtual_tracking.store(true, std::memory_order_release);
}

// Called under g_watch_lock. Invalidate each affected slot before opening
// it in bulk. Only a failed bulk restore needs individual page retries.
static void OpenVirtual(uint32_t at, uint32_t end, bool forget, bool fault = false) noexcept {
    while (at < end) {
        const auto limit = VirtualPage(at).end.load(std::memory_order_relaxed);
        if (!limit && !VirtualPage(at).closed) { at += kPage; continue; }
        const auto first = at;
        bool closed = false;
        do {
            auto& page = VirtualPage(at);
            if (forget) page.end.store(0, std::memory_order_release);
            if (page.closed) {
                closed = true;
                page.since.store(fault ? kRetryTag | (GetTickCount64() + 1000) : 0, std::memory_order_release);
            }
            at += kPage;
        } while (at < end && at < limit && VirtualPage(at).end.load(std::memory_order_relaxed) == limit);
        if (!closed) continue;
        DWORD old;
        const bool opened = VirtualProtect(g_base + first, at - first, PAGE_READWRITE, &old);
        for (auto pos = first; pos < at; pos += kPage) {
            auto& page = VirtualPage(pos);
            if (page.closed && (opened || VirtualProtect(g_base + pos, kPage, PAGE_READWRITE, &old)))
                page.closed = false;
        }
    }
}

static void ForgetVirtualPages(uint32_t first, uint64_t end) noexcept {
    if (first >= kLargeEnd || end <= kLargeBase || !g_virtual_tracking.load(std::memory_order_acquire)) return;
    std::lock_guard watch(g_watch_lock);
    OpenVirtual(std::max(first, kLargeBase), uint32_t(std::min<uint64_t>(end, kLargeEnd)), true);
}

void ClearSnapshotRanges() noexcept { ForgetVirtualPages(kLargeBase, kLargeEnd); }

// Protection established here can only help later parents. A zero budget
// performs a lock-free query and never changes page state.
static bool VirtualUnchanged(uint32_t va, uint32_t bytes, uint64_t epoch, uint32_t& budget) noexcept {
    const auto limit = VirtualPage(va).end.load(std::memory_order_acquire);
    if (va + bytes > limit) return false;
    const auto first = va & ~(kPage - 1), end = (va + bytes + kPage - 1) & ~(kPage - 1);
    for (auto at = first; at < end; at += kPage) {
        if (VirtualPage(at).end.load(std::memory_order_acquire) != limit) return false;
        const auto since = VirtualPage(at).since.load(std::memory_order_acquire);
        if (since && since <= epoch) continue;
        if (!budget || (since && since < kRetryTag) || (since & ~kRetryTag) > GetTickCount64()) return false;
        std::unique_lock watch(g_watch_lock, std::try_to_lock);
        if (!watch.owns_lock() || ScopedGuestWrite::OverlapsVirtual(first, end)) return false;
        if (VirtualPage(first).end.load(std::memory_order_relaxed) != limit) return false;
        const auto now = GetTickCount64();
        const auto begin = at;
        const auto stop = std::min(end, begin + std::min(budget, 128u) * kPage);
        while (at < stop) {
            const auto& page = VirtualPage(at);
            if (page.end.load(std::memory_order_relaxed) != limit || page.closed ||
                (page.since.load(std::memory_order_relaxed) & ~kRetryTag) > now) break;
            at += kPage;
        }
        if (at == begin) return false;
        const auto count = (at - begin) / kPage;
        budget -= count;
        DWORD old;
        const bool closed = VirtualProtect(g_base + begin, at - begin, PAGE_READONLY, &old);
        const bool partial = !closed && !VirtualProtect(g_base + begin, at - begin, PAGE_READWRITE, &old);
        const auto activation = closed ? g_snapshot_epoch.fetch_add(1, std::memory_order_acq_rel) + 1
                                       : kRetryTag | (now + 1000);
        if (closed) g_snapshot_arms.fetch_add(count, std::memory_order_relaxed);
        for (auto p = begin; p < at; p += kPage) {
            auto& page = VirtualPage(p);
            page.closed = closed || partial;
            page.since.store(activation, std::memory_order_release);
        }
        return false;
    }
    return true;
}

static bool ProtectPages(uint32_t page, uint32_t count, DWORD access) {
    bool success = true;
    auto set = [&](uint8_t* at, size_t bytes) {
        DWORD old;
        if (!VirtualProtect(at, bytes, access, &old)) success = false;
    };
    const uint32_t pa = page * kPage;
    const uint32_t bytes = count * kPage;
    // The low edge repeats the last 15 physical pages plus wrapped page zero,
    // which Windows maps as two separate views.
    constexpr uint32_t edge_pa = kPhysicalSize - uint32_t(kEdge) + kPage;
    if (pa + bytes > edge_pa) {
        const uint32_t first = std::max(pa, edge_pa);
        set(g_base - (kPhysicalSize - first + kPage), pa + bytes - first);
    }
    set(g_base + kPhysical64k + pa, bytes);
    set(g_base + kPhysical16m + pa, bytes);
    if (page) {
        set(g_base + kPhysical4k + pa - kPage, bytes);
    } else {
        set(g_base - kPage, kPage);
        set(g_base + kSpace - kPage, kPage);
        if (count > 1) set(g_base + kPhysical4k, bytes - kPage);
    }
    return success;
}

// Caller holds g_watch_lock. Invalidate before any alias becomes writable.
static bool Open(uint32_t page, bool cpu_fault = false) {
    const bool geometry = g_geometry_armed[page];
    if (geometry && cpu_fault) g_snapshot_faults.fetch_add(1, std::memory_order_relaxed);
    g_geometry_armed[page] = false;
    const uint64_t prior = g_snapshot_since[page].load(std::memory_order_relaxed);
    if (prior) g_snapshot_since[page].store(kRetryTag | (GetTickCount64() + 1000), std::memory_order_release);
    g_page_writes[page].fetch_add(1);
    g_writes.fetch_add(1, std::memory_order_release);
    const bool open = ProtectPages(page, 1, PAGE_READWRITE);
    g_watched[page] = g_partial_protection[page] = !open;
    return open;
}

// Newly reserved runs were wholly writable. On failure undo the entire
// attempt, retaining handler ownership if any read-only alias survived.
static bool ArmPages(uint32_t page, uint32_t count, bool geometry) {
    const bool closed = ProtectPages(page, count, PAGE_READONLY);
    const bool partial = !closed && !ProtectPages(page, count, PAGE_READWRITE);
    for (uint32_t p = page; p < page + count; ++p) {
        g_watched[p] = closed || partial;
        g_partial_protection[p] = partial;
        g_geometry_armed[p] = closed && geometry;
        if (!closed) g_snapshot_since[p].store(kRetryTag | (GetTickCount64() + 1000), std::memory_order_release);
    }
    if (closed && geometry) g_snapshot_arms.fetch_add(count, std::memory_order_relaxed);
    return closed;
}

static LONG CALLBACK OnWatchedWrite(EXCEPTION_POINTERS* e) {
    const EXCEPTION_RECORD& r = *e->ExceptionRecord;
    constexpr ULONG_PTR kWrite = 1;
    if (r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r.ExceptionInformation[0] != kWrite) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    uintptr_t at = r.ExceptionInformation[1];
    uintptr_t base = reinterpret_cast<uintptr_t>(g_base);
    uint64_t va = at - base;
    if (at < base && at >= base - kEdge) va = kSpace - (base - at);
    if (va >= kLargeBase && va < kLargeEnd) {
        if (!g_virtual_tracking.load(std::memory_order_acquire)) return EXCEPTION_CONTINUE_SEARCH;
        const auto first = uint32_t(va) & ~(kPage - 1);
        std::lock_guard watch(g_watch_lock);
        auto& page = VirtualPage(first);
        if (!page.closed && !page.end.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;
        if (page.closed) {
            g_snapshot_faults.fetch_add(1, std::memory_order_relaxed);
            OpenVirtual(first, first + kPage, false, true);
            if (!page.closed) return EXCEPTION_CONTINUE_EXECUTION;
        }
        // Another writer can have opened the page before we acquired the lock.
        MEMORY_BASIC_INFORMATION mi;
        if (VirtualQuery(reinterpret_cast<void*>(at), &mi, sizeof(mi)) && mi.Protect == PAGE_READWRITE)
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (va < kPhysical64k || va >= kSpace) return EXCEPTION_CONTINUE_SEARCH;
    uint32_t page = PhysicalFromVirtual(uint32_t(va)) / kPage;
    std::lock_guard<std::mutex> lock(g_watch_lock);
    if (g_watched[page]) {
        if (Open(page, true)) return EXCEPTION_CONTINUE_EXECUTION;
    }
    // another thread opened it between the fault and the lock
    MEMORY_BASIC_INFORMATION mi;
    bool open = VirtualQuery(reinterpret_cast<void*>(at), &mi, sizeof(mi)) && mi.Protect == PAGE_READWRITE;
    return open ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

bool Watch(uint32_t pa, uint32_t size) {
    uint64_t end = uint64_t(pa) + size;
    if (!g_watch_handler_ready || !size || end > kPhysicalSize) return false;
    uint32_t first = pa / kPage;
    uint32_t last = uint32_t((end + kPage - 1) / kPage);
    std::lock_guard<std::recursive_mutex> allocation(g_lock);
    for (uint32_t p = first; p < last; p++)
        if (!g_physical_committed[p]) return false;
    std::lock_guard<std::mutex> lock(g_watch_lock);
    if (ScopedGuestWrite::Overlaps(first, last)) return false;
    for (uint32_t p = first; p < last;) {
        if (g_watched[p]) {
            if (g_partial_protection[p]) return false;
            p++;
            continue;
        }
        uint32_t start = p;
        while (p < last && !g_watched[p]) ++p;
        if (!ArmPages(start, p - start, false)) return false;
    }
    return true;
}

static void UnwatchLocked(uint64_t start, uint64_t end) {
    if (start < kLargeEnd && end > kLargeBase && g_virtual_tracking.load(std::memory_order_acquire))
        OpenVirtual(uint32_t(std::max<uint64_t>(start, kLargeBase)), uint32_t(std::min<uint64_t>(end, kLargeEnd)), false);
    for (uint64_t at = std::max<uint64_t>(start, kPhysical64k); at < end; at += kPage) {
        uint32_t page = PhysicalFromVirtual(uint32_t(at)) / kPage;
        if (g_watched[page]) Open(page);
    }
}
void Unwatch(uint32_t va, uint32_t size) {
    if (!size || (!InPhysical(va) && (va < kLargeBase || va >= kLargeEnd))) return;
    const uint64_t end = std::min<uint64_t>(uint64_t(va) + size, kSpace);
    std::lock_guard<std::mutex> lock(g_watch_lock);
    UnwatchLocked(va & ~(kPage - 1), end);
}

ScopedGuestWrite* ScopedGuestWrite::active_ = nullptr;
ScopedGuestWrite::ScopedGuestWrite(uint32_t va, uint32_t size) noexcept {
    const uint64_t end = std::min<uint64_t>(uint64_t(va) + size, kSpace);
    if (!size || (end <= kPhysical64k && (va >= kLargeEnd || end <= kLargeBase))) return;
    start_ = std::max(va & ~(kPage - 1), kLargeBase);
    end_ = (end + kPage - 1) & ~uint64_t(kPage - 1);
    std::lock_guard lock(g_watch_lock);
    next_ = active_;
    active_ = this;
    UnwatchLocked(start_, end_);
}
ScopedGuestWrite::~ScopedGuestWrite() {
    if (!end_) return;
    // Preserve the caller's OS error across destruction of the write interval.
    const DWORD error = GetLastError();
    {
        std::lock_guard lock(g_watch_lock);
        auto** link = &active_;
        while (*link != this) link = &(*link)->next_;
        *link = next_;
    }
    SetLastError(error);
}
bool ScopedGuestWrite::Overlaps(uint32_t first, uint32_t last) noexcept {
    const uint64_t lo = uint64_t(first) * kPage, hi = uint64_t(last) * kPage;
    for (auto* w = active_; w; w = w->next_) {
        auto overlaps = [&](uint64_t start, uint64_t end) { return w->start_ < end && start < w->end_; };
        if (overlaps(kPhysical64k + lo, kPhysical64k + hi) || overlaps(kPhysical16m + lo, kPhysical16m + hi)) return true;
        if (!first && overlaps(kSpace - kPage, kSpace)) return true;
        if (hi > kPage && overlaps(kPhysical4k + std::max<uint64_t>(lo, kPage) - kPage, kPhysical4k + hi - kPage)) return true;
    }
    return false;
}
bool ScopedGuestWrite::OverlapsVirtual(uint32_t first, uint32_t end) noexcept {
    for (auto* w = active_; w; w = w->next_)
        if (w->start_ < end && first < w->end_) return true;
    return false;
}

uint64_t SnapshotEpoch() noexcept { return g_snapshot_epoch.load(std::memory_order_acquire); }
uint64_t SnapshotFaults() noexcept { return g_snapshot_faults.load(std::memory_order_relaxed); }
uint64_t SnapshotArmedPages() noexcept { return g_snapshot_arms.load(std::memory_order_relaxed); }

bool SnapshotSpanUnchanged(const uint8_t* source, size_t bytes, uint64_t parent_epoch, uint32_t& budget) noexcept {
    const uintptr_t va = uintptr_t(source) - uintptr_t(g_base);
    if (!g_watch_handler_ready || !parent_epoch || parent_epoch >= kRetryTag || !bytes || bytes > (2u << 20) ||
        va >= kSpace || bytes > kSpace - va) return false;
    if (va >= kLargeBase && va < kLargeEnd)
        return VirtualUnchanged(uint32_t(va), uint32_t(bytes), parent_epoch, budget);
    if (va < kPhysical64k) return false;
    const uint32_t pa = PhysicalFromVirtual(uint32_t(va));
    if (!pa || bytes > kPhysicalSize - pa) return false;
    const uint32_t first = pa / kPage, end = uint32_t((pa + bytes + kPage - 1) / kPage);
    for (uint32_t p = first; p < end; ++p) {
        const uint64_t since = g_snapshot_since[p].load(std::memory_order_acquire);
        if (since && since <= parent_epoch) continue;
        if (!budget || (since && since < kRetryTag) || ((since & kRetryTag) && (since & ~kRetryTag) > GetTickCount64()))
            return false;

        // New evidence can only help later parents. Retain the normal exact
        // comparison for this entire parent even when every protect succeeds.
        std::unique_lock allocation(g_lock, std::try_to_lock);
        if (!allocation.owns_lock() || !g_physical.ContainsAllocation(pa, uint32_t(bytes))) return false;
        std::unique_lock watch(g_watch_lock, std::try_to_lock);
        if (!watch.owns_lock() || ScopedGuestWrite::Overlaps(first, end)) return false;
        const uint64_t now = GetTickCount64();
        uint32_t available = std::min(budget, 128u);
        while (p < end && available) {
            const auto admit = [&](uint32_t q) {
                const uint64_t s = g_snapshot_since[q].load(std::memory_order_relaxed);
                return (!s || ((s & kRetryTag) && (s & ~kRetryTag) <= now)) && !g_partial_protection[q];
            };
            if (!admit(p)) { ++p; continue; }
            const uint32_t begin = p;
            const bool already_watched = g_watched[p] != 0;
            while (p < end && p - begin < available && admit(p) && bool(g_watched[p]) == already_watched) ++p;
            const uint32_t n = p - begin;
            budget -= n;
            available -= n;
            if (!already_watched && !ArmPages(begin, n, true)) continue;
            // Publish the epoch only after every alias is closed, so a
            // concurrent Begin may use it only after that instant.
            g_snapshot_tracking = true;
            const uint64_t activation = g_snapshot_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
            for (uint32_t q = begin; q < p; ++q) g_snapshot_since[q].store(activation, std::memory_order_release);
        }
        return false;
    }
    return true;
}
#else
bool Watch(uint32_t, uint32_t) { return false; }
void Unwatch(uint32_t, uint32_t) {}
ScopedGuestWrite::ScopedGuestWrite(uint32_t, uint32_t) noexcept {}
ScopedGuestWrite::~ScopedGuestWrite() = default;
bool ScopedGuestWrite::Overlaps(uint32_t, uint32_t) noexcept { return false; }
bool ScopedGuestWrite::OverlapsVirtual(uint32_t, uint32_t) noexcept { return false; }
void RegisterSnapshotRange(uint32_t, uint32_t) noexcept {}
void ClearSnapshotRanges() noexcept {}
uint64_t SnapshotEpoch() noexcept { return 0; }
uint64_t SnapshotFaults() noexcept { return 0; }
uint64_t SnapshotArmedPages() noexcept { return 0; }
bool SnapshotSpanUnchanged(const uint8_t*, size_t, uint64_t, uint32_t&) noexcept { return false; }
#endif

Stats Query() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Stats s{};
    s.total_pages = kPhysicalSize / kPage;
    uint64_t committed = g_committed_pages;
    s.virtual_committed = uint32_t(committed);
    s.physical_used = uint32_t(g_physical.Used() / kPage);
    s.system_used = uint32_t(g_system.Used() / kPage);
    uint64_t used = committed + s.physical_used + s.system_used;
    s.available_pages = used >= s.total_pages ? 0 : uint32_t(s.total_pages - used);
    return s;
}

namespace {
constexpr uint64_t kRamHashStart = 14695981039346656037ull;
constexpr uint64_t kRamMetadataLimit = 64ull << 20;
constexpr char kRamMagic[] = {'X', 'E', 'X', 'R', 'A', 'M', '0', '1'};

uint64_t RamHash(uint64_t hash, const void* data, size_t size) {
    for (size_t i = 0; i < size; ++i) hash = (hash ^ static_cast<const uint8_t*>(data)[i]) * 1099511628211ull;
    return hash;
}

class RamOutput {
public:
    explicit RamOutput(std::ostream& stream) : stream_(stream) {}
    void Bytes(const void* data, size_t size) {
        stream_.write(static_cast<const char*>(data), std::streamsize(size));
        if (!stream_) throw std::runtime_error("RAM image output failed");
        hash_ = RamHash(hash_, data, size);
        bytes_ += size;
    }
    void Number(uint64_t value, unsigned size = 4) {
        uint8_t bytes[8];
        for (unsigned i = 0; i < size; ++i) bytes[i] = uint8_t(value >> (i * 8));
        Bytes(bytes, size);
    }
    void MetadataEnd() {
        if (bytes_ > kRamMetadataLimit) throw std::runtime_error("RAM image metadata exceeds bound");
    }
    void Finish() { Number(hash_, 8); }
private:
    std::ostream& stream_;
    uint64_t hash_ = kRamHashStart, bytes_ = 0;
};

class RamInput {
public:
    explicit RamInput(std::istream& stream) : stream_(stream) {}
    void Bytes(void* data, size_t size) {
        if (metadata_ && size > kRamMetadataLimit - bytes_) throw std::runtime_error("RAM image metadata exceeds bound");
        stream_.read(static_cast<char*>(data), std::streamsize(size));
        if (!stream_) throw std::runtime_error("RAM image truncated or unreadable");
        hash_ = RamHash(hash_, data, size);
        bytes_ += size;
    }
    uint64_t Number(unsigned size = 4) {
        uint8_t bytes[8];
        Bytes(bytes, size);
        uint64_t value = 0;
        for (unsigned i = 0; i < size; ++i) value |= uint64_t(bytes[i]) << (i * 8);
        return value;
    }
    uint32_t Count(uint32_t maximum) {
        uint32_t n = uint32_t(Number());
        if (n > maximum) throw std::runtime_error("RAM image count exceeds bound");
        return n;
    }
    void MetadataEnd() { metadata_ = false; }
    void Finish() {
        const uint64_t expected = hash_;
        if (Number(8) != expected) throw std::runtime_error("RAM image checksum mismatch");
        if (stream_.peek() != std::char_traits<char>::eof() || stream_.bad())
            throw std::runtime_error("RAM image trailing data or read failure");
    }
private:
    std::istream& stream_;
    uint64_t hash_ = kRamHashStart, bytes_ = 0;
    bool metadata_ = true;
};

using RamMap = std::map<uint32_t, uint32_t>;
void WriteRamMap(RamOutput& out, const RamMap& map) {
    out.Number(map.size());
    for (const auto& [address, size] : map) { out.Number(address); out.Number(size); }
}
RamMap ReadRamMap(RamInput& in) {
    RamMap map;
    const uint32_t count = in.Count(1u << 20);
    uint32_t last = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t address = uint32_t(in.Number()), size = uint32_t(in.Number());
        if ((i && address <= last) || !size) throw std::runtime_error("RAM image unordered/empty map record");
        map.emplace(address, size);
        last = address;
    }
    return map;
}
void CheckRamFlags(const std::vector<uint8_t>& flags) {
    if (std::any_of(flags.begin(), flags.end(), [](uint8_t c) { return c > 1; }))
        throw std::runtime_error("RAM image invalid commit flag");
}
void CheckRamMap(const RamMap& map, uint32_t begin, uint32_t end, uint32_t align) {
    uint64_t previous = begin;
    for (const auto& [address, size] : map) {
        if (address < previous || (address % align) || (size % align) || uint64_t(address) + size > end)
            throw std::runtime_error("RAM image overlapping/out-of-range allocator map");
        previous = uint64_t(address) + size;
    }
}
struct RamMapping {
    uint8_t* base = Reserve();
    ~RamMapping() { if (base) UnmapSpace(base); }
};
void CommitRamMap(uint8_t* base, const std::vector<uint8_t>& flags, bool physical) {
    for (size_t i = 0; i < flags.size();) {
        if (!flags[i]) { ++i; continue; }
        const size_t first = i;
        while (i < flags.size() && flags[i]) ++i;
        void* address = base + (physical ? kPhysical64k : 0) + first * kPage;
        const size_t bytes = (i - first) * kPage;
#ifdef _WIN32
        bool ok = VirtualAlloc(address, bytes, MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
        bool ok = physical || mprotect(address, bytes, PROT_READ | PROT_WRITE) == 0;
#endif
        if (!ok) throw std::runtime_error("RAM image staging commit failed");
    }
}
bool RamError(std::string* error, const char* message) {
    if (error) *error = message;
    return false;
}
}  // namespace

// Numeric allocator state only. No mutex, host pointer, handle, or cache entry is serialized.
struct RamImage {
    bool ready = false;
    std::array<Ranges, 5> pools;
    RamMap stack_tops;
    std::map<uint32_t, Reservation> reservations;
    std::vector<uint8_t> committed = std::vector<uint8_t>(kPhysical64k / kPage);
    std::vector<uint8_t> physical = std::vector<uint8_t>(kPhysicalSize / kPage);
    std::vector<uint32_t> page_writes = std::vector<uint32_t>(kPhysicalSize / kPage);
    uint64_t writes = 0, reservation_pages = 0;

    void Capture() {
        // The RAM image format has only one protection per reservation. Do not read PAGE_NOACCESS.
        for (const auto& [_, r] : g_reserved)
            if (std::any_of(r.access.begin(), r.access.end(), [](uint8_t p) { return p != 0; }))
                throw std::runtime_error("RAM image cannot represent per-page virtual protection");
        ready = g_ranges_ready;
        pools = {g_physical, g_system, g_stacks, g_virtual, g_large};
        stack_tops = g_stack_tops;
        reservations = g_reserved;
        committed = g_committed;
        physical = g_physical_committed;
        for (size_t i = 0; i < page_writes.size(); ++i) page_writes[i] = g_page_writes[i].load();
        writes = g_writes.load();
        std::array<uint64_t, 5> used;
        for (size_t i=0;i<pools.size();++i) used[i]=pools[i].used_bytes_;
        Validate();
        for (size_t i=0;i<pools.size();++i)
            if (used[i]!=pools[i].used_bytes_) throw std::runtime_error("RAM image inconsistent allocation counter");
        if (reservation_pages != g_committed_pages) throw std::runtime_error("RAM image inconsistent reservation counter");
    }
    void Write(RamOutput& out) const {
        out.Number(ready, 1);
        for (const auto& pool : pools) { WriteRamMap(out, pool.free_); WriteRamMap(out, pool.used_); }
        WriteRamMap(out, stack_tops);
        out.Number(reservations.size());
        for (const auto& [address, r] : reservations) {
            out.Number(address); out.Number(r.size); out.Number(r.protect);
            out.Bytes(r.commit.data(), r.commit.size());
        }
        out.Bytes(committed.data(), committed.size());
        out.Bytes(physical.data(), physical.size());
        out.Number(writes, 8);
        out.Number(std::count_if(page_writes.begin(), page_writes.end(), [](uint32_t n) { return n != 0; }));
        for (size_t i = 0; i < page_writes.size(); ++i) if (page_writes[i]) {
            out.Number(i); out.Number(page_writes[i]);
        }
        out.MetadataEnd();
    }
    void Read(RamInput& in) {
        const uint8_t flag = uint8_t(in.Number(1));
        if (flag > 1) throw std::runtime_error("RAM image invalid allocator state");
        ready = flag != 0;
        for (auto& pool : pools) { pool.free_ = ReadRamMap(in); pool.used_ = ReadRamMap(in); }
        stack_tops = ReadRamMap(in);
        const uint32_t count = in.Count(kPhysical64k / kLargePage);
        uint64_t previous = 0;
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t address = uint32_t(in.Number()), size = uint32_t(in.Number()), protect = uint32_t(in.Number());
            if (!size || address % kLargePage || size % kLargePage || address < previous ||
                uint64_t(address) + size > kPhysical64k)
                throw std::runtime_error("RAM image invalid reservation extent");
            Reservation r{size, protect, std::vector<uint8_t>(size / kPage)};
            in.Bytes(r.commit.data(), r.commit.size());
            reservations.emplace(address, std::move(r));
            previous = uint64_t(address) + size;
        }
        in.Bytes(committed.data(), committed.size());
        in.Bytes(physical.data(), physical.size());
        writes = in.Number(8);
        const uint32_t changed = in.Count(uint32_t(page_writes.size()));
        uint32_t previous_page = 0;
        for (uint32_t i = 0; i < changed; ++i) {
            const uint32_t page = uint32_t(in.Number()), n = uint32_t(in.Number());
            if (page >= page_writes.size() || (i && page <= previous_page) || !n)
                throw std::runtime_error("RAM image invalid write counter");
            page_writes[page] = n;
            previous_page = page;
        }
        in.MetadataEnd();
        Validate();
    }
    void Validate() {
        CheckRamFlags(committed); CheckRamFlags(physical);
        constexpr uint32_t begin[] = {kLargePage,kSystemBase,kStackBase,kVirtualBase,kLargeBase};
        constexpr uint32_t end[] = {kPhysicalSize,kSystemEnd,kStackEnd,kVirtualEnd,kLargeEnd};
        constexpr uint32_t align[] = {kPage,16,kLargePage,kLargePage,kLargePage};
        for (size_t i = 0; i < pools.size(); ++i) {
            auto& pool = pools[i];
            CheckRamMap(pool.free_,begin[i],end[i],align[i]);
            CheckRamMap(pool.used_,begin[i],end[i],align[i]);
            RamMap combined = pool.free_;
            pool.used_bytes_ = 0;
            for (const auto& [address,size] : pool.used_) {
                if (!combined.emplace(address,size).second) throw std::runtime_error("RAM image allocator overlap");
                pool.used_bytes_ += size;
            }
            CheckRamMap(combined,begin[i],end[i],align[i]);
            if (!ready && !combined.empty()) throw std::runtime_error("RAM image inactive allocator has ranges");
            if (ready && i < 3) {
                uint64_t covered = begin[i];
                for (const auto& [address,size] : combined) {
                    if (address != covered) throw std::runtime_error("RAM image incomplete allocator coverage");
                    covered += size;
                }
                if (covered != end[i]) throw std::runtime_error("RAM image incomplete allocator coverage");
            }
        }
        reservation_pages = 0;
        uint64_t previous = 0;
        for (const auto& [address,r] : reservations) {
            if (!ready || !r.size || address % kLargePage || r.size % kLargePage || address < previous ||
                uint64_t(address)+r.size > kPhysical64k || r.commit.size() != r.size/kPage)
                throw std::runtime_error("RAM image invalid reservation metadata");
            CheckRamFlags(r.commit);
            for (size_t p = 0; p < r.commit.size(); ++p) if (r.commit[p]) {
                if (!committed[address/kPage+p]) throw std::runtime_error("RAM image reservation lacks committed page");
                ++reservation_pages;
            }
            previous = uint64_t(address)+r.size;
        }
        // Virtual ranges are held by reservations, rather than Ranges::used_.
        for (size_t i = 3; i < pools.size(); ++i) {
            if (!pools[i].used_.empty()) throw std::runtime_error("RAM image unexpected virtual used range");
            RamMap all = pools[i].free_;
            for (const auto& [address,r] : reservations) if (address >= begin[i] && address < end[i]) {
                if (!all.emplace(address,r.size).second) throw std::runtime_error("RAM image reserved/free overlap");
            }
            CheckRamMap(all,begin[i],end[i],align[i]);
            uint64_t covered = begin[i];
            for (const auto& [address,size] : all) {
                if (address != covered) throw std::runtime_error("RAM image incomplete virtual coverage");
                covered += size;
            }
            if (ready && covered != end[i]) throw std::runtime_error("RAM image incomplete virtual coverage");
        }
        for (const auto& [top,bottom] : stack_tops) {
            const uint32_t size = pools[2].SizeOf(bottom);
            if (size <= kLargePage || uint64_t(bottom)+size != top) throw std::runtime_error("RAM image invalid stack top");
        }
        if (stack_tops.size() != pools[2].used_.size()) throw std::runtime_error("RAM image missing stack top");
        for (size_t i : {size_t(1),size_t(2)}) for (const auto& [address,size] : pools[i].used_) {
            const uint32_t first=(address+(i==2?kLargePage:0))/kPage;
            const uint32_t end=uint32_t((uint64_t(address)+size+kPage-1)/kPage);
            for (uint32_t p=first;p<end;++p)
                if (!committed[p]) throw std::runtime_error("RAM image allocated virtual range lacks backing");
        }
        for (const auto& [address,size] : pools[0].used_) for (uint32_t p=address/kPage;p<(address+size)/kPage;++p)
            if (!physical[p]) throw std::runtime_error("RAM image physical allocation lacks backing");
        for (size_t p=0;p<page_writes.size();++p)
            if (page_writes[p] && !physical[p]) throw std::runtime_error("RAM image write counter lacks backing");
    }
    void Publish() noexcept {
        using std::swap;
        swap(g_physical,pools[0]); swap(g_system,pools[1]); swap(g_stacks,pools[2]);
        swap(g_virtual,pools[3]); swap(g_large,pools[4]);
        g_stack_tops.swap(stack_tops); g_reserved.swap(reservations);
        g_committed.swap(committed); g_physical_committed.swap(physical);
        g_ranges_ready=ready; g_committed_pages=reservation_pages;
        // Watches belong to old host caches, which this fresh-process API cannot restore.
        std::fill(g_watched.begin(),g_watched.end(),0);
        for (size_t p=0;p<page_writes.size();++p) g_page_writes[p].store(page_writes[p]);
        g_writes.store(writes);
    }
};

bool SaveRamQuiesced(std::ostream& stream, RamImageStats* stats, std::string* error) {
    if (error) error->clear();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::lock_guard<std::mutex> watch_lock(g_watch_lock);
    if (!g_base) return RamError(error,"RAM image requires initialized memory");
    try {
        RamImage image;
        image.Capture();
        RamOutput out(stream);
        out.Bytes(kRamMagic,sizeof(kRamMagic)); out.Number(1); out.Number(kPage);
        image.Write(out);
        RamImageStats result;
        for (bool physical : {false,true}) {
            const auto& map = physical ? image.physical : image.committed;
            for (size_t page=0;page<map.size();++page) if (map[page]) {
                const uint8_t* bytes=g_base+(physical?kPhysical64k:0)+page*kPage;
                const bool zero=std::all_of(bytes,bytes+kPage,[](uint8_t c){return !c;});
                out.Number(uint32_t(page)|(physical?0x80000000u:0)); out.Number(!zero,1);
                if (!zero) {out.Bytes(bytes,kPage);result.payload_bytes+=kPage;}
                else ++result.zero_pages;
                ++(physical?result.physical_pages:result.virtual_pages);
            }
        }
        out.Finish();
        if (stats) *stats=result;
        return true;
    } catch (const std::exception& e) { return RamError(error,e.what()); }
}

bool RestoreRamFresh(std::istream& stream, RamImageStats* stats, std::string* error) {
    if (error) error->clear();
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::lock_guard<std::mutex> watch_lock(g_watch_lock);
    if (!g_base || g_ranges_ready || !g_reserved.empty() || !g_stack_tops.empty() || g_writes.load() ||
        std::any_of(g_committed.begin(),g_committed.end(),[](uint8_t c){return c!=0;}) ||
        std::any_of(g_physical_committed.begin(),g_physical_committed.end(),[](uint8_t c){return c!=0;}) ||
        std::any_of(g_watched.begin(),g_watched.end(),[](uint8_t c){return c!=0;}))
        return RamError(error,"RAM restore requires fresh initialized memory before any execution or allocations");
    try {
        RamInput in(stream);
        char magic[sizeof(kRamMagic)];in.Bytes(magic,sizeof(magic));
        if (std::memcmp(magic,kRamMagic,sizeof(magic)) || in.Number()!=1 || in.Number()!=kPage)
            throw std::runtime_error("RAM image incompatible format");
        RamImage image;image.Read(in);
        RamMapping mapping;
        if (!mapping.base) throw std::runtime_error("RAM image staging reservation failed");
        CommitRamMap(mapping.base,image.committed,false);CommitRamMap(mapping.base,image.physical,true);
        RamImageStats result;
        for (bool physical : {false,true}) {
            const auto& map=physical?image.physical:image.committed;
            for (size_t page=0;page<map.size();++page) if (map[page]) {
                if (in.Number()!=(uint32_t(page)|(physical?0x80000000u:0))) throw std::runtime_error("RAM image page order mismatch");
                const uint64_t encoding=in.Number(1);
                if (encoding>1) throw std::runtime_error("RAM image unknown page encoding");
                if (encoding) {
                    in.Bytes(mapping.base+(physical?kPhysical64k:0)+page*kPage,kPage);
                    result.payload_bytes+=kPage;
                } else ++result.zero_pages; // a newly committed mapping is zero initialized
                ++(physical?result.physical_pages:result.virtual_pages);
            }
        }
        in.Finish();
        image.Publish();
        uint8_t* previous=g_base;
        g_base=std::exchange(mapping.base,nullptr);
        UnmapSpace(previous);
        if (stats) *stats=result;
        return true;
    } catch (const std::exception& e) { return RamError(error,e.what()); }
}

}  // namespace mem
