#pragma once
// RexLiveless guest ABI, backed by this title's runtime and renderer-independent kernel.
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <optional>
#include <stdexcept>
#include <vector>
#include "kernel/kernel.h"

#define REX_FUNC(name) void name(PPCContext& ctx, uint8_t* base)

namespace rexglue_guide::guest {
using Func = PPCFunc*;
struct InvalidMemory : std::runtime_error { InvalidMemory() : std::runtime_error("invalid guest memory") {} };
struct InsufficientBuffer : std::runtime_error { InsufficientBuffer() : std::runtime_error("guest buffer too small") {} };
bool ValidRange(uint32_t address, size_t size);
uint8_t* At(uint32_t address, size_t size = 1);
void Check(const void* p, size_t size);
inline void* Copy(void* to, const void* from, size_t size) {
  Check(to, size); Check(from, size); return std::memcpy(to, from, size);
}
inline void* Fill(void* to, int value, size_t size) { Check(to, size); return std::memset(to, value, size); }

template <typename T> constexpr T Swap(T value) {
  if constexpr (sizeof(T) == 8) return T(__builtin_bswap64(uint64_t(value)));
  if constexpr (sizeof(T) == 4) return T(__builtin_bswap32(uint32_t(value)));
  if constexpr (sizeof(T) == 2) return T(__builtin_bswap16(uint16_t(value)));
  return value;
}
template <typename T> inline T LoadBE(const uint8_t* p) {
  Check(p, sizeof(T)); T value; std::memcpy(&value, p, sizeof(T)); return rexglue_guide::guest::Swap(value);
}
template <typename T> inline void StoreBE(uint8_t* p, T value) {
  Check(p, sizeof(T)); value = rexglue_guide::guest::Swap(value); std::memcpy(p, &value, sizeof(T));
}
inline uint16_t Load16(const uint8_t* p) { return LoadBE<uint16_t>(p); }
inline uint32_t Load32(const uint8_t* p) { return LoadBE<uint32_t>(p); }
inline uint64_t Load64(const uint8_t* p) { return LoadBE<uint64_t>(p); }
inline void Store16(uint8_t* p, uint16_t value) { StoreBE(p, value); }
inline void Store32(uint8_t* p, uint32_t value) { StoreBE(p, value); }
inline void Store64(uint8_t* p, uint64_t value) { StoreBE(p, value); }
inline void Return(PPCContext& ctx, uint32_t value) { ctx.r[3] = value; }
inline uint32_t Arg(PPCContext& ctx, int n) {
  if (n < 0 || n > 31) throw InvalidMemory();
  return n < 8 ? uint32_t(ctx.r[3 + n]) : Load32(At(uint32_t(ctx.r[1]) + 0x54 + 8 * (n - 8), 4));
}
Func Original(const char* name);
void CallOriginal(const char* name, PPCContext& ctx, uint8_t* base);
void InstallExports();
void Shutdown();
bool Stopping();
bool WaitForStop(std::chrono::milliseconds delay);
bool RunAsync(std::function<void()> work);
uint32_t RunningTitleId();
void Broadcast(uint32_t id, uint32_t data);
void SignalEvent(uint32_t handle, bool set);
bool StartOverlapped(uint32_t address);
void CompleteOverlapped(uint32_t address, uint32_t result, std::optional<uint32_t> extended = {},
                        std::optional<uint32_t> length = {});
// XMsg returns HRESULT synchronously and reports Win32 completion through XOVERLAPPED.
void CompleteMessage(PPCContext& ctx, uint32_t overlapped, uint32_t result);
inline uint32_t SystemHeapAlloc(uint32_t size) { return mem::AllocSystem(size); }
inline void SystemHeapFree(uint32_t address) { if (address) mem::FreeSystem(address); }
std::vector<uint8_t> TitleMetadata(uint64_t id);
std::string TitleString(uint16_t id);
}  // namespace rexglue_guide::guest

// Packed XLive structs require a scalar with the guest's byte order, not RexGlue classes.
namespace rex {
template <typename T> struct BE {
  T value{};
  operator T() const { return rexglue_guide::guest::Swap(value); }
  BE& operator=(T v) { value = rexglue_guide::guest::Swap(v); return *this; }
};
namespace kernel {
using X_RESULT = uint32_t;
using X_HRESULT = uint32_t;
inline constexpr uint32_t X_ERROR_SUCCESS = 0, X_ERROR_INVALID_PARAMETER = 87,
    X_ERROR_INSUFFICIENT_BUFFER = 122, X_ERROR_CANCELLED = 1223, X_ERROR_IO_PENDING = 997;
inline constexpr uint32_t X_E_SUCCESS = 0, X_E_FAIL = 0x80004005, X_E_INVALIDARG = 0x80070057;
}
}
