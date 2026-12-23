#include "gpu/xenos_format.h"
#include "xam/xam.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#else
// SDL dialogs use the window icon. Keep the guest texture validation below.
constexpr uint32_t ERROR_SUCCESS = 0, ERROR_NOT_SUPPORTED = 50, ERROR_INVALID_PARAMETER = 87;
#endif

namespace hellboy {
namespace {
#ifdef _WIN32
std::mutex icon_lock;
std::unique_ptr<std::remove_pointer_t<HICON>, decltype(&DestroyIcon)> icon(nullptr, DestroyIcon);

#endif
bool Mapped(uint32_t address, uint32_t size) {
    if (!address || !size || address > UINT32_MAX - (size - 1)) return false;
    for (uint64_t p = address & ~(mem::kPage - 1); p < uint64_t(address) + size; p += mem::kPage)
        if (!mem::IsCommitted(uint32_t(p))) return false;
    return true;
}

#ifdef _WIN32
HICON MakeIcon(const xenos::TextureFetch& t, const uint8_t* rgba, uint32_t pitch) {
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), LONG(t.width), -LONG(t.height), 1, 32, BI_RGB};
    void* bits = nullptr;
    const uint32_t mask_pitch = ((t.width + 15) / 16) * 2;
    std::vector<uint8_t> mask(mask_pitch * t.height);
    HBITMAP color = CreateDIBSection(nullptr, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!color) return nullptr;
    auto out = static_cast<uint8_t*>(bits);
    for (uint32_t y = 0; y < t.height; ++y) {
        for (uint32_t x = 0; x < t.width; ++x) {
            const auto pixel = rgba + y * pitch + x * 4;
            auto component = [&](uint8_t i) { return i < 4 ? pixel[i] : i == 5 ? 255 : 0; };
            const int alpha = component(t.swizzle[3]);
            if (!alpha) mask[y * mask_pitch + x / 8] |= 0x80 >> (x % 8);
            for (int i = 2; i >= 0; --i) *out++ = uint8_t((component(t.swizzle[i]) * alpha + 127) / 255);
            *out++ = uint8_t(alpha);
        }
    }
    HBITMAP mono = CreateBitmap(t.width, t.height, 1, 1, mask.data());
    ICONINFO info{TRUE, 0, 0, mono, color};
    HICON result = mono ? CreateIconIndirect(&info) : nullptr;
    if (mono) DeleteObject(mono);
    DeleteObject(color);
    return result;
}
#endif
}  // namespace

#ifdef _WIN32
HICON CopyGuideIcon() {
    std::lock_guard lock(icon_lock);
    return icon ? CopyIcon(icon.get()) : nullptr;
}

#endif
// 8254ABC0 copies the six fetch dwords to +16. 8254AC78 supplies the locked image separately.
XAM_EXPORT(0x1D7, Refresh) {
    if (!a[0] && !a[1]) {
#ifdef _WIN32
        std::lock_guard lock(icon_lock);
        icon.reset();
#endif
        return ERROR_SUCCESS;
    }
    if (!Mapped(a[0], 40) || !a[1]) return ERROR_INVALID_PARAMETER;
    uint32_t fetch[6];
    for (uint32_t i = 0; i < 6; ++i) fetch[i] = kernel::R32(a[0] + 16 + 4 * i);
    auto t = xenos::DecodeTextureFetch(fetch);
    const auto& format = xenos::Info(t.format);
    if (a[2] || t.dimension != xenos::Dimension::D2 || t.stacked_layers != 1 || t.exp_adjust ||
        format.host != DXGI_FORMAT_R8G8B8A8_UNORM || format.convert == xenos::Convert::Unsupported ||
        t.width * t.height > 1024 * 1024 || xenos::texture_source.load()) return ERROR_NOT_SUPPORTED;
    for (unsigned i = 0; i < 4; ++i)
        if (t.swizzle[i] > 5 || t.sign[i] != xenos::Sign::Unsigned) return ERROR_NOT_SUPPORTED;
    t.base = t.mip_base = 0;
    auto level = xenos::Levels(t).front();
    if (level.x || level.y) return ERROR_NOT_SUPPORTED;
    if (level.pitch_blocks < t.width) return ERROR_INVALID_PARAMETER;
    uint32_t bytes = t.tiled ? level.face_stride : ((t.height - 1) * level.pitch_blocks + t.width) * format.bytes;
    if (!Mapped(a[1], bytes)) return ERROR_INVALID_PARAMETER;
#ifdef _WIN32
    std::vector<uint8_t> rgba;
    uint32_t pitch;
    xenos::LoadLevel(static_cast<const uint8_t*>(kernel::HostPtr(a[1])), t, level, 0, rgba, pitch);
    HICON replacement = MakeIcon(t, rgba.data(), pitch);
    if (!replacement) return ERROR_GEN_FAILURE;
    std::lock_guard lock(icon_lock);
    icon.reset(replacement);
#endif
    return ERROR_SUCCESS;
}
}  // namespace hellboy
