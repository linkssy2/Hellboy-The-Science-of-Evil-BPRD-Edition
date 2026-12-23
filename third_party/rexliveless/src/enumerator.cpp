#include "enumerator.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include "guest.h"

namespace rexglue_guide::enumerator {
uint8_t* StaticEnumerator::AppendItem() {
  if (!item_size() || items_.size() > 16 * 1024 * 1024 - item_size()) throw std::length_error("enumerator too large");
  items_.resize(items_.size() + item_size()); ++count_;
  return items_.data() + items_.size() - item_size();
}
uint32_t StaticEnumerator::WriteItems(uint32_t, uint8_t* buffer, uint32_t* written_count) {
  const uint32_t count = std::min(count_ - current_, items_per_enumerate());
  if (!count) return kNoMoreFiles;
  guest::Copy(buffer, items_.data() + size_t(current_) * item_size(), size_t(count) * item_size());
  current_ += count;
  if (written_count) *written_count = count;
  return 0;
}
uint32_t Create(std::unique_ptr<Enumerator> e, uint32_t user, uint32_t app, uint32_t open, uint32_t close,
                uint32_t flags, uint32_t extra, uint8_t** private_data) {
  if (private_data) *private_data = nullptr;
  if (!e || extra > 1024 * 1024 || !e->item_size() ||
      uint64_t(e->items_per_enumerate()) * e->item_size() > 16 * 1024 * 1024) return 0;
  const uint32_t address = guest::SystemHeapAlloc(24 + extra);
  if (!address) return 0;
  uint8_t* header = guest::At(address, 24 + extra);
  guest::Fill(header, 0, 24 + extra);
  guest::Store32(header, app); guest::Store32(header + 4, open); guest::Store32(header + 8, close);
  guest::Store32(header + 12, user); guest::Store32(header + 16, e->items_per_enumerate());
  guest::Store32(header + 20, flags);
  std::shared_ptr<Enumerator> object(std::move(e));
  object->guest = address;
  const uint32_t handle = kernel::NewHandle(object);
  if (private_data && extra) *private_data = header + 24;
  return handle;
}
}
using namespace rexglue_guide::guest;
extern "C" REX_FUNC(__imp__XamEnumerate) {
  auto e = std::dynamic_pointer_cast<rexglue_guide::enumerator::Enumerator>(kernel::FromHandle(Arg(ctx, 0)));
  if (!e) return CallOriginal("__imp__XamEnumerate", ctx, base);
  const uint32_t buffer_ptr = Arg(ctx, 2), length = Arg(ctx, 3), returned_ptr = Arg(ctx, 4), overlapped = Arg(ctx, 5);
  if (!returned_ptr && !overlapped) return Return(ctx, 87);
  if (returned_ptr) At(returned_ptr, 4);
  if (overlapped) At(overlapped, 28);
  const uint64_t needed = uint64_t(e->items_per_enumerate()) * e->item_size();
  uint32_t result = 122, count = 0;
  if (buffer_ptr && length >= needed) {
    uint8_t* buffer = At(buffer_ptr, length);
    Fill(buffer, 0, length);
    result = e->WriteItems(buffer_ptr, buffer, &count);
  }
  if (returned_ptr) { Store32(At(returned_ptr, 4), result == 0 ? count : 0); return Return(ctx, result); }
  CompleteOverlapped(overlapped, result, result, result == 0 ? count : 0);
  Return(ctx, 997);
}
extern "C" REX_FUNC(__imp__XamGetPrivateEnumStructureFromHandle) {
  auto e = std::dynamic_pointer_cast<rexglue_guide::enumerator::Enumerator>(kernel::FromHandle(Arg(ctx, 0)));
  if (!e) return CallOriginal("__imp__XamGetPrivateEnumStructureFromHandle", ctx, base);
  uint8_t* out = At(Arg(ctx, 1), 4);
  if (!out) return Return(ctx, 87);
  Store32(out, e->guest);
  Return(ctx, 0);
}
