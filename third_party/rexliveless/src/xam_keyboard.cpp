// The title's keyboard uses the host Guide without borrowing RexGlue's dispatcher.
#include <future>
#include <memory>
#include <optional>
#include "guest.h"
#include "keyboard.h"
using namespace rexglue_guide::guest;
namespace {
std::u16string ReadString(uint32_t address) {
  std::u16string result;
  if (!address) return result;
  for (uint32_t i = 0; i < 4096; ++i) {
    const char16_t c = Load16(At(address + i * 2, 2));
    if (!c) return result;
    result.push_back(c);
  }
  throw InvalidMemory();
}
}
extern "C" REX_FUNC(__imp__XamShowKeyboardUI) {
  const uint32_t buffer = Arg(ctx, 5), capacity = Arg(ctx, 6), overlapped = Arg(ctx, 7);
  if (!buffer || !capacity || capacity > 4096) return Return(ctx, 87);
  At(buffer, size_t(capacity) * 2);
  if (overlapped) At(overlapped, 28);
  auto answer = std::make_shared<std::promise<std::optional<std::string>>>();
  auto result = answer->get_future().share();
  rexglue_guide::KeyboardRequest request;
  request.text = rexglue_guide::Utf16ToUtf8(ReadString(Arg(ctx, 2)));
  request.title = rexglue_guide::Utf16ToUtf8(ReadString(Arg(ctx, 3)));
  request.description = rexglue_guide::Utf16ToUtf8(ReadString(Arg(ctx, 4)));
  request.masked = (Arg(ctx, 1) & 0x80) != 0;
  request.max_length = capacity - 1;
  request.done = [answer](auto text) { answer->set_value(std::move(text)); };
  if (!rexglue_guide::ShowTitleKeyboard(std::move(request)))
    return CallOriginal("__imp__XamShowKeyboardUI", ctx, base);
  Broadcast(9, 1);
  auto complete = [result, buffer, capacity, overlapped]() -> uint32_t {
    uint32_t status = 0, extended = 1223;
    while (result.wait_for(std::chrono::milliseconds(20)) != std::future_status::ready)
      if (Stopping()) { if (overlapped) CompleteOverlapped(overlapped, 0, 1223, 0); return 1223; }
    try {
      if (const auto text = result.get()) {
        const auto wide = rexglue_guide::Utf8ToUtf16(*text);
        auto* out = At(buffer, size_t(capacity) * 2);
        const size_t count = std::min<size_t>(wide.size(), capacity - 1);
        for (size_t n = 0; n < count; ++n) Store16(out + n * 2, wide[n]);
        Store16(out + count * 2, 0);
        extended = 0;
      }
    } catch (const std::exception&) { status = extended = 87; }
    if (overlapped) CompleteOverlapped(overlapped, status, extended, 0);
    Broadcast(9, 0);
    return status;
  };
  if (overlapped) {
    StartOverlapped(overlapped);
    if (!RunAsync([complete] { complete(); })) CompleteOverlapped(overlapped, 1223, 1223, 0);
    return Return(ctx, 997);
  }
  Return(ctx, complete());
}
