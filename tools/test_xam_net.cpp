// clang++ -std=c++20 -march=x86-64-v2 -Isdk/runtime tools/test_xam_net.cpp -lws2_32 -o out/test_xam_net.exe
// Real XAM exports. Only loopback is used, with an ephemeral UDP port.
#undef NDEBUG
#include <cassert>
#include "xam/net.cpp"

namespace app {
int Instance() { return 1; }  // 127.0.0.1, no interface discovery
Renderer DefaultRenderer() { return Renderer::D3D11; }
Settings& Get() { static Settings s; return s; }
std::recursive_mutex& UiLock() { static std::recursive_mutex m; return m; }
}
namespace logx { void Write(Level, const char*, ...) {} }
namespace mem {
bool IsCommitted(uint32_t va) { return va >= 0x1000 && va < 0x2000; }
uint32_t AllocSystem(uint32_t, uint32_t) { std::abort(); }
void FreeSystem(uint32_t) { std::abort(); }
ScopedGuestWrite::ScopedGuestWrite(uint32_t, uint32_t) noexcept {}
ScopedGuestWrite::~ScopedGuestWrite() = default;
}
namespace kernel {
uint8_t* g_base;
ExportFn exports[0x200]{};
void RegisterExport(Library lib, uint32_t ordinal, ExportFn fn) {
    assert(lib == Library::Xam && ordinal < std::size(exports) && !exports[ordinal]);
    exports[ordinal] = fn;
}
ObjectRef event;
uint32_t NewHandle(ObjectRef o) { event = o; return 42; }
ObjectRef FromHandle(uint32_t h) { return h == 42 ? event : nullptr; }
bool CloseHandle(uint32_t h) { assert(h == 42); event.reset(); return true; }
int32_t SetEvent(Object& o) { o.signal = 1; return 0; }
int32_t ResetEvent(Object& o) { o.signal = 0; return 0; }
uint32_t Wait(const std::vector<ObjectRef>&, bool, int64_t, bool) { std::abort(); }
std::string ReadCString(uint32_t, size_t) { std::abort(); }
const xex::Image& LoadedImage() { std::abort(); }
}

static uint32_t call(uint32_t ordinal, std::initializer_list<uint32_t> args = {}) {
    PPCContext ctx{};
    std::copy(args.begin(), args.end(), &ctx.r[3]);
    assert(kernel::exports[ordinal]);
    kernel::exports[ordinal](ctx, kernel::g_base);
    return uint32_t(ctx.r[3]);
}

int main() {
    using namespace kernel;
    uint8_t memory[0x2000]{};
    g_base = memory;
    constexpr uint32_t key = 0x1000, value = 0x1100, size = 0x1200, addr = 0x1300;
    call(0x1C, {789});
    std::thread([] { assert(call(0x1B) == 0); }).join();
    assert(call(0x1B) == 789);
    const auto e = call(0x1D);
    assert(call(0x1F, {e}) && event->signal);
    assert(call(0x20, {e}) && !event->signal);
    assert(call(0x1E, {e}) && !call(0x1F, {e}) && call(0x1B) == WSA_INVALID_HANDLE);

    W64(key, 123);
    W32(value, 28);
    W32(value + 24, 99);
    assert(call(0x4D, {1, key, value}) == WSAEINVAL);
    assert(!call(0x45, {1, key, 0, 0, 0, 1}));
    assert(!call(0x4D, {1, key, value}) && R32(value) == 28 && !R32(value + 24));
    assert(!call(0x45, {1, key, 0, 0, 0, 16}));
    assert(call(0x4D, {1, key, value}) == WSAEINVAL);
    assert(call(0x3B, {1, addr, 1, key, value}) == WSAENETDOWN);
    assert(call(0x3D, {1, 0x7F000001, value}) == WSAENETDOWN);
    assert(call(0x4A, {1, value}) == 1 && !R32(value));
    assert(call(0x135, {key}) == 0x80151802 && !R64(key));
    assert(call(0x135, {0x1FFC}) == 0x80070057);

    W8(value, 13);
    W8(value + 2, 4);
    assert(!call(0x33, {1, value}));
    assert(call(0x4E, {1, 1, 0, size}) == WSAEMSGSIZE && R32(size) == 13);
    assert(!call(0x4E, {1, 1, key, size}) && R8(key + 2) == 4);
    W8(key + 2, 6);
    assert(!call(0x4F, {1, 1, key, 13}));
    assert(call(0x4F, {1, 1, key, 12}) == WSAEMSGSIZE);
    assert(!call(0x4E, {1, 1, value, size}) && R8(value + 2) == 6);
    assert(call(0x4E, {1, 99, value, size}) == WSAEINVAL);
    assert(call(0x4F, {1, 2, value, 4}) == WSAEINVAL);

    auto sock = call(3, {1, AF_INET, SOCK_DGRAM, IPPROTO_UDP});
    assert(!call(0xB, {1, sock, addr, 16}));
    assert(!call(9, {1, sock, addr, size}) && R32(addr + 4) == 0x7F000001);
    assert(call(0x18, {1, sock, value, 8, 0, addr, 16}) == 8);
    assert(Wait(Find(sock).s, false, 1000));
    assert(call(0x12, {1, sock, key, 8, MSG_PEEK}) == 8);
    assert(call(0x14, {1, sock, key, 8}) == 8 && R64(key) == R64(value));
    for (unsigned option = 2; option <= 9; ++option) {
        assert(!call(0x4E, {1, option, value, size}) && R32(size) == 4);
        assert(R32(value) == (option % 2 ? 1 : 8));
    }
    assert(!call(4, {1, sock}) && !call(0x34, {1}));
    std::puts("PASS XAM WSA events, errors, offline addresses, QoS, options and loopback counters");
    std::fflush(stdout);
    std::_Exit(0);  // the SDK socket pump runs until process exit
}
