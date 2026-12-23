#pragma once
#include <cstdint>

struct ImDrawData;
namespace gpu {
class Backend;
constexpr uint32_t kUiTextures = 4096;  // descriptor zero is the ImGui font atlas
constexpr uint64_t kUiTextureBudget = 256ull << 20;

// Called with app::UiLock held. Resolve public IDs only in the finished draw data.
void BeginUiTextures(Backend& backend);
void EndUiTextures(ImDrawData* draws);
void DetachUiTextures(Backend& backend);
}  // namespace gpu
