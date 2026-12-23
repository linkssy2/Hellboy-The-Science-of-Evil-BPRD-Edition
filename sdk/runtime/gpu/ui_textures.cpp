#include "gpu/ui_textures.h"
#include "gpu/backend.h"

#include <imgui.h>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace gpu {
namespace {
static_assert(sizeof(ImTextureID) == sizeof(uint64_t));
constexpr uint64_t kTag = 0xc0de000000000000ull;
struct Texture {
    uint32_t width, height;
    std::vector<uint8_t> pixels;
    uint64_t native = 0;
    bool deleted = false;
};
std::unordered_map<uint64_t, Texture> textures;
uint64_t serial = 0, bytes = 0;
Backend* owner = nullptr;
thread_local Backend* frame = nullptr;
bool pending = false;
}  // namespace

uint64_t CreateUiTexture(uint32_t width, uint32_t height, const uint8_t* rgba) {
    if (!frame || !rgba || !width || !height || width > 4096 || height > 4096) return 0;
    const uint64_t size = uint64_t(width) * height * 4;
    if (size > kUiTextureBudget - bytes || textures.size() >= kUiTextures - 1 || serial == 0x0000ffffffffffffull)
        return 0;
    const uint64_t id = kTag | ++serial;
    try {
        auto& t = textures.emplace(id, Texture{width, height, std::vector<uint8_t>(rgba, rgba + size)}).first->second;
        t.native = frame->MakeUiTexture(width, height, rgba);
        if (t.native) {
            bytes += size;
            return id;
        }
    } catch (const std::bad_alloc&) {}
    textures.erase(id);
    return 0;
}

void DestroyUiTexture(uint64_t id) {
    std::lock_guard lock(app::UiLock());
    auto it = textures.find(id);
    if (it == textures.end() || it->second.deleted) return;
    bytes -= it->second.pixels.size();
    if (!it->second.native) {
        textures.erase(it);
        return;
    }
    // Defer release through the next UI frame, even for an image just added to this frame's draw list.
    it->second.pixels.clear();
    it->second.deleted = pending = true;
}

void DetachUiTextures(Backend& backend) {
    if (owner != &backend) return;
    for (auto& [id, t] : textures) t.native = 0;
    owner = frame = nullptr;
}

void BeginUiTextures(Backend& backend) {
    if (owner && owner != &backend) DetachUiTextures(*owner);
    owner = frame = &backend;
    if (!pending) return;
    for (auto it = textures.begin(); it != textures.end();) {
        if (!it->second.deleted) { ++it; continue; }
        if (it->second.native) backend.QueueUiTextureDelete(it->second.native);
        it = textures.erase(it);
    }
    pending = false;
}

void EndUiTextures(ImDrawData* draws) {
    Backend* backend = frame;
    frame = nullptr;
    if (!backend || !draws || !serial) return;
    for (int l = 0; l < draws->CmdListsCount; ++l) {
        for (ImDrawCmd& cmd : draws->CmdLists[l]->CmdBuffer) {
            const uint64_t id = uint64_t(cmd.TextureId);
            if ((id & 0xffff000000000000ull) != kTag) continue;
            auto it = textures.find(id);
            if (it != textures.end()) {
                Texture& t = it->second;
                if (!t.native && !t.deleted) {
                    // The new device may need to retry an upload on a later frame.
                    try { t.native = backend->MakeUiTexture(t.width, t.height, t.pixels.data()); }
                    catch (const std::bad_alloc&) {}
                }
                if (t.native) {
                    cmd.TextureId = ImTextureID(t.native);
                    continue;
                }
            }
            // Even an empty draw can bind its texture in ImGui 1.91.
            cmd.TextureId = ImGui::GetIO().Fonts->TexID;
            cmd.ElemCount = 0;
        }
    }
}
}  // namespace gpu
