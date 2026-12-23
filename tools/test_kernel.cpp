// Exercise the guest ABI without booting the game or registering unrelated exports.
#include <cassert>
#include <cstdio>
#include <thread>
#include "kernel/exports.h"
#undef KERNEL_EXPORT
#undef KERNEL_DATA
#define KERNEL_EXPORT(ord, name) static uint64_t test_##name(PPCContext& ctx, const Args& a)
#define KERNEL_DATA(ord, name, size) static constexpr uint32_t kdata_##name = 0x80000000 + 32 * ord
#include "kernel/xboxkrnl.cpp"
#include "kernel/video.cpp"

// No game module, guest CPU or title clock is started by this fixture.
void ppc_fpscr_changed(PPCContext&) { std::abort(); }
namespace dispatch {
PPCFunc* const* Table() { std::abort(); }
PPCFunc* const* Imports() { std::abort(); }
}
namespace kernel {
uint8_t* g_base;
uint32_t ExportAddress(Library, uint32_t) { std::abort(); }
void InitCriticalSection(uint32_t) { std::abort(); }
void LogGuestStack(PPCContext&, int) { std::abort(); }
int64_t GuestNs() { std::abort(); }
uint64_t CallGuest(PPCContext&, uint32_t fn, const uint32_t* args, size_t n) {
    assert(fn == 42 && n == 3 && args[0] == 1 && args[1] == 2 && args[2] == 3);
    return 0;
}
std::string ReadAnsiString(uint32_t s) {
    return std::string(static_cast<char*>(HostPtr(R32(s + 4))), R16(s));
}
}
namespace logx { void Write(Level, const char*, ...) {} }

int main() {
    using namespace kernel;
    assert(mem::Init());
    g_base = mem::Base();
    PPCContext ctx{};
    auto call = [&](auto fn, std::initializer_list<uint32_t> args) {
        std::fill(ctx.r + 3, ctx.r + 11, 0);
        std::copy(args.begin(), args.end(), ctx.r + 3);
        return uint32_t(fn(ctx, Args{ctx}));
    };
    uint32_t pool = call(test_ExAllocatePoolWithTag, {4096, 1});
    assert(pool && pool % 4096 == 0 && mem::AllocationSize(pool) == 4096);
    assert(call(test_ExAllocatePoolWithTag, {UINT32_MAX}) == 0);
    auto physical = call(test_MmAllocatePhysicalMemory, {0, 1234, 4});
    assert(mem::InPhysical(physical) && mem::AllocationSize(physical) >= 1234);
    mem::FreePhysical(physical);

    uint32_t base = 0, size = 8192;
    assert(!mem::AllocateVirtual(base, size, mem::kMemCommit, 4));
    W32(pool, base + 1);
    W32(pool + 4, 4096);
    assert(!call(test_NtProtectVirtualMemory, {pool, pool + 4, 2, pool + 8}));
    assert(R32(pool) == base && R32(pool + 4) == 8192 && R32(pool + 8) == 4);
    mem::RegionInfo info;
    assert(mem::QueryVirtual(base, info) && info.protect == 2 && info.size == 8192);
    assert(!call(test_NtProtectVirtualMemory, {pool, pool + 4, 4, pool + 8}));
    assert(R32(pool + 8) == 2);
    W32(base, 123);
    assert(call(test_NtProtectVirtualMemory, {pool, pool + 4, 0x40, pool + 8}) == kAccessDenied);
    assert(!mem::FreeVirtual(base, size, mem::kMemRelease));

    auto event = std::make_shared<Object>(ObjType::Event);
    auto handle = NewHandle(event);
    AddNamed("pulse", event);
    W32(pool + 4, pool + 16);
    W16(pool + 16, 5);
    W32(pool + 20, pool + 32);
    std::memcpy(HostPtr(pool + 32), "pulse", 5);
    assert(call(test_ObOpenObjectByName, {pool, kdata_ExMutantObjectType, 0, pool + 48}) == kObjectTypeMismatch);
    assert(!call(test_ObOpenObjectByName, {pool, kdata_ExEventObjectType, 0, pool + 48}));
    assert(FromHandle(R32(pool + 48)) == event);
    assert(call(test_NtPulseEvent, {0}) == kInvalidHandle);
    for (bool manual : {false, true}) {
        event->notification = manual;
        auto other = std::make_shared<Object>(ObjType::Event);
        uint32_t status[2]{};
        auto waiter = [&](int i) { status[i] = Wait({other, event}, false, -20000000, false); };
        std::thread one(waiter, 0), two(waiter, 1);
        auto end = std::chrono::steady_clock::now() + std::chrono::seconds(1);
        for (;;) {
            std::this_thread::yield();
            std::lock_guard lock(DispatchLock());
            if (event->waiters.size() == 2) break;
            assert(std::chrono::steady_clock::now() < end);
        }
        assert(!call(test_NtPulseEvent, {handle, pool + 48}) && !R32(pool + 48));
        assert(Wait({event}, false, 0, false) == kTimeout);
        SetEvent(*other);
        one.join();
        two.join();
        assert(status[0] + status[1] == (manual ? 2u : 1u));
    }
    auto semaphore = std::make_shared<Object>(ObjType::Semaphore);
    semaphore->limit = 1;
    auto sem = NewHandle(semaphore);
    W64(pool, 0);
    assert(call(test_NtSignalAndWaitForSingleObjectEx, {sem, handle, 1, 0, pool}) == kTimeout);
    assert(call(test_NtSignalAndWaitForSingleObjectEx, {sem, handle, 1, 0, pool}) == kSemaphoreLimitExceeded);
    assert(call(test_NtSignalAndWaitForSingleObjectEx, {handle, sem, 1, 0, pool}) == kSuccess);
    assert(semaphore->signal == 0 && event->signal == 1);
    auto thread = std::make_shared<Thread>();
    thread->ctx = &ctx;
    auto thread_handle = NewHandle(thread);
    assert(!call(test_NtQueueApcThread, {thread_handle, 42, 1, 2, 3}));
    assert(RunApcs(*thread) && !RunApcs(*thread));
    thread->signal = 1;
    assert(call(test_NtQueueApcThread, {thread_handle, 42}) == 0xC000004B && !RunApcs(*thread));
    assert(call(test_NtQueueApcThread, {handle, 42}) == kObjectTypeMismatch);
    W32(pool, 0x12345678);
    W32(pool + 4, 12);
    W32(pool + 0x90, 1);
    W32(pool + 0x200, 0x5678);
    assert(!call(test_VdSetSystemCommandBufferGpuIdentifierAddress, {pool + 0x200}));
    assert(!call(test_VdSetSystemCommandBuffer, {pool}));
    W32(pool, 0);
    assert(call(test_VdQuerySystemCommandBuffer, {}) == 1);
    assert(!call(test_VdGetSystemCommandBuffer, {pool + 0x100, pool + 0x204}));
    assert(R32(pool + 0x100) == 0x12345678 && R32(pool + 0x104) == 12);
    assert(R32(pool + 0x190) == 1 && R32(pool + 0x204) == 0x5678);
    assert(!call(test_VdSetSystemCommandBufferGpuIdentifierAddress, {0}));
    assert(!call(test_VdSetSystemCommandBuffer, {0}) && !call(test_VdQuerySystemCommandBuffer, {}));
    call(test_ExFreePool, {pool});
    assert(!mem::AllocationSize(pool));
    std::puts("PASS kernel memory, events, signal-and-wait, named handles, APC and command descriptor");
}
