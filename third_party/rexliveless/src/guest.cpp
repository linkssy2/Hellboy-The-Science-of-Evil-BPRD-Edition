#include "guest.h"
#include <atomic>
#include <condition_variable>
#include <future>
#include <map>
#include <mutex>
#include <string_view>
#include "live.h"
#include "live_sessions.h"
#include "net.h"
#include "xam/xam.h"
#include "log.h"

#define REX_ROUTE(name, ordinal) extern "C" REX_FUNC(__imp__##name);
#include "guest_exports.inc"
#undef REX_ROUTE

namespace rexglue_guide::guest {
namespace {
struct Entry { const char* name; uint32_t ordinal; Func replacement; Func original = nullptr; };
Entry entries[] = {
#define REX_ROUTE(name, ordinal) {"__imp__" #name, ordinal, __imp__##name},
#include "guest_exports.inc"
#undef REX_ROUTE
};
std::atomic<bool> stopping{true};
std::mutex tasks_mutex;
std::condition_variable tasks_cv;
std::vector<std::future<void>> tasks;
std::mutex overlapped_mutex;
std::map<uint32_t, kernel::ThreadRef> overlapped_threads;

void Failed(Entry& entry, PPCContext& ctx, uint32_t result) {
  RG_WARN("RexLiveless: {} failed ({})", entry.name, result);
  if (std::string_view(entry.name).starts_with("__imp__NetDll_")) {
    net::GuestError(result == 87 ? 10014 : 10022); ctx.r[3] = 0xFFFFFFFF;
  } else if (std::string_view(entry.name) == "__imp__XMsgStartIORequest") {
    CompleteMessage(ctx, uint32_t(ctx.r[5]), result);
  } else if (std::string_view(entry.name) == "__imp__XMsgInProcessCall") {
    ctx.r[3] = 0x80070000u | result;
  } else ctx.r[3] = result;
}
template <size_t N> void Dispatch(PPCContext& ctx, uint8_t* base) {
  Entry& entry = entries[N];
  try {
    if (stopping) {
      // Hellboy can issue XSessionEnd and XSessionDelete while the host exits.
      // After withdrawal, the local XAM fallback would acknowledge a session it never owned.
      const uint32_t message = uint32_t(ctx.r[4]);
      if (entry.ordinal == 0x1F7 && uint32_t(ctx.r[3]) == 0xFB &&
          message >= 0xB0010 && message <= 0xB001C)
        return CompleteMessage(ctx, uint32_t(ctx.r[5]), 995);  // ERROR_OPERATION_ABORTED
      if (entry.original) entry.original(ctx, base);
      else ctx.r[3] = 50;
      return;
    }
    if (std::string_view(entry.name).starts_with("__imp__NetDll_") && !net::UsesReplacement(entry.name, ctx)) {
      CallOriginal(entry.name, ctx, base); return;
    }
    entry.replacement(ctx, base);
  }
  catch (const InvalidMemory&) { Failed(entry, ctx, 87); }
  catch (const InsufficientBuffer&) { Failed(entry, ctx, 122); }
  catch (const std::exception& e) { RG_WARN("RexLiveless: {}: {}", entry.name, e.what()); Failed(entry, ctx, 1627); }
}
template <size_t... N> void Install(std::index_sequence<N...>) {
  ((entries[N].original = kernel::FindExport(kernel::Library::Xam, entries[N].ordinal),
    kernel::RegisterExport(kernel::Library::Xam, entries[N].ordinal, Dispatch<N>)), ...);
}
std::vector<uint8_t> TitleEntry(uint16_t section, uint64_t id) {
  const auto& image = kernel::LoadedImage();
  char title[9]; std::snprintf(title, sizeof(title), "%08X", image.title_id);
  for (const auto& resource : image.resources) {
    if (resource.name != title || resource.size < 24 || !image.Contains(resource.va, resource.size)) continue;
    const uint8_t* data = image.Ptr(resource.va);
    if (Load32(data) != 0x58444246) continue;
    const uint64_t count = Load32(data + 12), capacity = Load32(data + 8);
    const uint64_t offset = 24 + capacity * 18 + uint64_t(Load32(data + 16)) * 8;
    if (count > capacity || offset > resource.size) return {};
    for (uint64_t n = 0; n < count; ++n) {
      const uint8_t* e = data + 24 + n * 18;
      if (Load16(e) != section || Load64(e + 2) != id) continue;
      const uint64_t first = offset + Load32(e + 10), length = Load32(e + 14);
      if (first > resource.size || length > resource.size - first) return {};
      return {data + first, data + first + length};
    }
  }
  return {};
}
}

bool ValidRange(uint32_t address, size_t size) {
  if (!kernel::g_base || !address || size > 0x100000000ull - address) return false;
  if (!size) return true;
  const uint64_t end = uint64_t(address) + size;
  for (uint64_t page = address & ~uint64_t(mem::kPage - 1); page < end; page += mem::kPage)
    if (!mem::IsCommitted(uint32_t(page))) return false;
  return true;
}
uint8_t* At(uint32_t address, size_t size) {
  if (!address) return nullptr;
  if (!ValidRange(address, size)) throw InvalidMemory();
  return kernel::g_base + address;
}
void Check(const void* p, size_t size) {
  if (!size) return;
  if (!p) throw InvalidMemory();
  const uintptr_t ptr = reinterpret_cast<uintptr_t>(p), base = reinterpret_cast<uintptr_t>(kernel::g_base);
  if (kernel::g_base && ptr >= base && ptr - base <= 0x100000000ull &&
      (ptr - base == 0x100000000ull || !ValidRange(uint32_t(ptr - base), size))) throw InvalidMemory();
}
Func Original(const char* name) {
  for (const Entry& e : entries) if (std::string_view(name) == e.name) return e.original;
  return nullptr;
}
void CallOriginal(const char* name, PPCContext& ctx, uint8_t* base) {
  if (Func fn = Original(name)) fn(ctx, base); else ctx.r[3] = 50; // ERROR_NOT_SUPPORTED
}
void InstallExports() {
  static std::once_flag installed;
  std::call_once(installed, [] { Install(std::make_index_sequence<std::size(entries)>{}); });
  stopping = false;
}
bool Stopping() { return stopping.load(); }
bool WaitForStop(std::chrono::milliseconds delay) {
  std::unique_lock lock(tasks_mutex);
  return tasks_cv.wait_for(lock, delay, [] { return stopping.load(); });
}
bool RunAsync(std::function<void()> work) {
  std::lock_guard lock(tasks_mutex);
  if (stopping) return false;
  std::erase_if(tasks, [](auto& future) { return future.wait_for(std::chrono::seconds(0)) == std::future_status::ready; });
  tasks.push_back(std::async(std::launch::async, [work = std::move(work)] {
    try { work(); } catch (const std::exception& e) { RG_WARN("RexLiveless background task: {}", e.what()); }
  }));
  return true;
}
void Shutdown() {
  std::vector<std::future<void>> pending;
  { std::lock_guard lock(tasks_mutex); stopping = true; pending.swap(tasks); }
  tasks_cv.notify_all();
  net::Shutdown();
  for (auto& future : pending) future.wait();
  sessions::Reset();
  std::lock_guard lock(overlapped_mutex);
  overlapped_threads.clear();
}
uint32_t RunningTitleId() { return kernel::g_base ? kernel::LoadedImage().title_id : 0; }
void Broadcast(uint32_t id, uint32_t data) { if (kernel::g_base && !Stopping()) xam::Notify(id, data); }
void SignalEvent(uint32_t handle, bool set) {
  const auto event = kernel::FromHandle(handle);
  if (event && event->type == kernel::ObjType::Event) {
    if (set) kernel::SetEvent(*event); else kernel::ResetEvent(*event);
  }
}
bool StartOverlapped(uint32_t address) {
  if (!address) return false;
  uint8_t* ov = At(address, 28);
  { std::lock_guard lock(overlapped_mutex); overlapped_threads[address] = kernel::CurrentRef(); }
  Store32(ov, 997); Store32(ov + 4, 0); Store32(ov + 24, 0);
  SignalEvent(Load32(ov + 12), false);
  return true;
}
void CompleteOverlapped(uint32_t address, uint32_t result, std::optional<uint32_t> extended,
                        std::optional<uint32_t> length) {
  if (!address || !ValidRange(address, 28)) return;
  uint8_t* ov = At(address, 28);
  kernel::ThreadRef thread;
  { std::lock_guard lock(overlapped_mutex);
    const auto it = overlapped_threads.find(address);
    if (it != overlapped_threads.end()) { thread = it->second; overlapped_threads.erase(it); }
  }
  if (!thread) thread = kernel::CurrentRef();
  const uint32_t written = length.value_or(result ? 0xFFFFFFFF : 0);
  const uint32_t routine = Load32(ov + 16), context = Load32(ov + 20), event = Load32(ov + 12);
  Store32(ov + 24, extended.value_or(result)); Store32(ov + 4, written); Store32(ov, result);
  SignalEvent(event, true);
  if (thread && routine) kernel::QueueApc(*thread, routine, result, written, context);
}
void CompleteMessage(PPCContext& ctx, uint32_t overlapped, uint32_t result) {
  const uint32_t hresult = result && !(result & 0x80000000u) ? (0x80070000u | result) : result;
  if (const auto thread = kernel::CurrentRef(); thread && ValidRange(thread->kthread, 0x164))
    Store32(At(thread->kthread + 0x160), overlapped ? 0 : result);
  if (overlapped) {
    if (!ValidRange(overlapped, 28)) return Return(ctx, 0x80070057u);
    StartOverlapped(overlapped);
    CompleteOverlapped(overlapped, result, hresult);
    return Return(ctx, 997);
  }
  Return(ctx, hresult);
}
std::vector<uint8_t> TitleMetadata(uint64_t id) { return TitleEntry(1, id); }
std::string TitleString(uint16_t id) {
  const auto table = TitleEntry(3, 1); // English, matching the runtime achievement list.
  if (table.size() < 14) return {};
  size_t at = 14;
  for (uint32_t n = 0, count = Load16(table.data() + 12); n < count && at + 4 <= table.size(); ++n) {
    const auto key = Load16(table.data() + at), length = Load16(table.data() + at + 2); at += 4;
    if (length > table.size() - at) return {};
    if (key == id) return {reinterpret_cast<const char*>(table.data() + at), length};
    at += length;
  }
  return {};
}
} // namespace rexglue_guide::guest
