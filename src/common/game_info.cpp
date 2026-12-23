#include "app/app.h"
#include "common/input.h"
#include "common/bindings.h"
#include "common/aspect.h"
#include "common/fps.h"
#include "common/graphics_options.h"
#include "common/shadow_resolution.h"
#include "common/prompts.h"
#include "common/rexliveless.h"
#include "kernel/kernel.h"
#include "xam/marketplace.h"
#include "xex/xex.h"

namespace hellboy {
int PrepareShaders(const std::filesystem::path&);
}

namespace {
// Out of Gas night sky. The mesh and its BC1 texture both have fully opaque alpha.
constexpr bool NightSky(uint64_t vs, uint64_t ps, uint32_t count) {
    return count == 1152 && vs == 0x2219be18cfc68008ULL && ps == 0x140732a6f838cb72ULL;
}

void Loaded() {
    hellboy::prompts::Install();
    static constexpr xam::MarketplaceSource packs[] = {
        {"47E06A75B669685527EA15C2232FFC0B8055520E4B", 105689088, "ffcc4311d387f1fddc9780bad75294597c24fdc0"},
        {"921DAF282790ED7332E711A345D8809630CBAB704B", 75722752, "be5cc68110d1779a5586d774e2e8b4af5d9dbee7"},
    };
    xam::ConfigureMarketplace(packs, kernel::LoadedImage().title_id == 0x4B4E07D3);
}
}

const app::GameInfo app::kGame = {
    .title = L"Hellboy: The Science of Evil",
    .short_title = L"Hellboy",
    .name = L"Hellboy",
    .log = "hellboy",
    .settings = "settings.toml",
    .splash = L"splash",
    .missing = L"Extract the Hellboy disc into assets beside default.xex.",
    .images = {{"default.xex", "Hellboy"}},
    .load = [](const void* table) {
        hellboy::bindings::Load(table);
        hellboy::fps::Load(table);
        hellboy::graphics::Load(table);
    },
    .save = [](void* table) {
        hellboy::bindings::Save(table);
        hellboy::fps::Save(table);
        hellboy::graphics::Save(table);
    },
    .loaded = Loaded,
    .message = hellboy::Message,
    .ui = hellboy::DrawGuide,
    .pad = hellboy::Pad,
    .voice_headset = false,  // XHV requests format 1 capture. The runtime records only format 2.
    .languages = {kEnglish, kFrench, kGerman, kSpanish, kItalian},
    .data_dir = hellboy::InitGuide,
    .input_captured = hellboy::GuideOpen,
    .opaque_alpha_roundoff = NightSky,
    .shadow_resolution = hellboy::ShadowResolution,
    .shadow_map_side = hellboy::ShadowMapSide,
    .shutdown = hellboy::ShutdownGuide,
    .draw_placement = hellboy::DrawPlacement,
    .prepare_shaders = hellboy::PrepareShaders,
    .before_swap = hellboy::Frame,
};
