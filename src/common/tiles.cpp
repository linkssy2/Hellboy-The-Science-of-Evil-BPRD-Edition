#include "xam/xam.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>
#else
#include <png.h>
#endif
#include <charconv>

namespace kernel {
namespace {
#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif
using namespace xam;

// All 32 images in this title's SPA are 64x64 PNGs.
constexpr uint32_t kSide = 64;
constexpr uint32_t kRow = kSide * sizeof(uint32_t);
using Tile = std::array<uint32_t, kSide * kSide>;

bool Valid(uint32_t address, uint32_t bytes) {
    return address && bytes && bytes <= mem::kPage && address <= UINT32_MAX - (bytes - 1) &&
           mem::IsCommitted(address) && mem::IsCommitted(address + bytes - 1);
}

bool Decode(std::vector<uint8_t>& png, Tile& pixels) {
#ifdef _WIN32
    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    UINT width = 0, height = 0;
    return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
           SUCCEEDED(factory->CreateStream(&stream)) &&
           SUCCEEDED(stream->InitializeFromMemory(png.data(), DWORD(png.size()))) &&
           SUCCEEDED(factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnLoad, &decoder)) &&
           SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&width, &height)) &&
           width == kSide && height == kSide &&
           SUCCEEDED(WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra)) &&
           SUCCEEDED(bgra->CopyPixels(nullptr, kRow, sizeof(pixels), reinterpret_cast<BYTE*>(pixels.data())));
#else
    png_image image{};
    image.version = PNG_IMAGE_VERSION;
    if (!png_image_begin_read_from_memory(&image, png.data(), png.size())) return false;
    image.format = PNG_FORMAT_BGRA;
    const bool ok = image.width == kSide && image.height == kSide &&
                    png_image_finish_read(&image, nullptr, pixels.data(), 0, nullptr);
    png_image_free(&image);
    return ok;
#endif
}

uint32_t ReadTile(const Args& a) {
    constexpr uint32_t kAchievement = 0, kGameIcon = 1, kByImageId = 9;
    if (!a[4] || (a[3] != 0 && a[3] != 0xFE)) return kErrorInvalidParameter;
    if ((a[1] && a[1] != LoadedImage().title_id) || a.Wide(2) > UINT32_MAX) return kErrorNotFound;
    if (a[0] != kAchievement && a[0] != kGameIcon && a[0] != kByImageId) return kErrorNotFound;
    auto png = AchievementImage(a[0] == kGameIcon && !a[2] ? 0x8000 : a[2]);
    if (png.empty()) return kErrorNotFound;
    const uint32_t buffer = a[4], stride = a[5];
    if (stride < kRow || a[6] < kSide) return kErrorInsufficientBuffer;
    if (buffer + uint64_t(stride) * (kSide - 1) + kRow > (1ull << 32)) return kErrorInvalidParameter;
    for (uint32_t y = 0; y < kSide; ++y)
        if (!Valid(buffer + y * stride, kRow)) return kErrorInvalidParameter;

    Tile pixels;
#ifdef _WIN32
    HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (FAILED(init) && init != RPC_E_CHANGED_MODE) return kErrorFunctionFailed;
    bool decoded = Decode(png, pixels);
    if (SUCCEEDED(init)) CoUninitialize();
#else
    bool decoded = Decode(png, pixels);
#endif
    if (!decoded) return kErrorFunctionFailed;
    // Little-endian BGRA words become guest ARGB. Preserve the texture's row padding.
    for (uint32_t y = 0; y < kSide; ++y)
        for (uint32_t x = 0; x < kSide; ++x)
            W32(buffer + y * stride + x * 4, pixels[y * kSide + x]);
    return kErrorSuccess;
}
}  // namespace

// (type, title, 64-bit image ID, user, texture, pitch, rows, overlapped)
XAM_EXPORT(0x2F5, XamReadTileToTexture) {
    if (a[7] && !Valid(a[7], 28)) return kErrorInvalidParameter;
    return Complete(a[7], ReadTile(a));
}

// XUSER_DATA, followed by optional title, large and small image ID outputs.
XAM_EXPORT(0x30A, XamParseGamerTileKey) {
    if (!Valid(a[0], 16)) return kErrorInvalidParameter;
    if (R8(a[0]) != 4) return kErrorSuccess;  // only Unicode keys are parsed
    uint32_t bytes = R32(a[0] + 8), text = R32(a[0] + 12);
    if (bytes < 48 || bytes > 100 || bytes % 2 || !Valid(text, bytes)) return kErrorInvalidParameter;
    if (bytes > 48 && R16(text + 48)) return kErrorInvalidParameter;
    char digits[24];
    for (unsigned i = 0; i < sizeof(digits); ++i) {
        uint16_t c = R16(text + i * 2);
        if (!c) return kErrorInvalidParameter;
        if (c > 127) return kErrorSuccess;
        digits[i] = char(c);
    }
    uint32_t values[3];
    for (unsigned i = 0; i < 3; ++i) {
        const char* first = digits + i * 8;
        if (std::from_chars(first, first + 8, values[i], 16).ptr != first + 8) return kErrorSuccess;
        if (a[i + 1] && !Valid(a[i + 1], 4)) return kErrorInvalidParameter;
    }
    for (unsigned i = 0; i < 3; ++i)
        if (a[i + 1]) W32(a[i + 1], values[i]);
    return kErrorSuccess;
}
}  // namespace kernel
