#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace input {
struct Pad;
}
namespace xenos { struct TextureFetch; }
namespace gpu {
namespace texturedumper { struct Image; }
struct Rect;
struct State;
struct Surface;
struct DrawArgs;
struct DrawConstants;
struct StreamFetch;
struct VertexStreamBounds;
struct WorldLayout;
class VariantWarmup;
}

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
enum class AspectRatio : uint32_t { Original, Display, Ratio21x9, Ratio32x9 };
enum class DrawPlacement { World, Interface, FullscreenVideo };
enum class Renderer : uint32_t { D3D11, D3D12, Vulkan };
inline const char* RendererName(Renderer r) {
    if (r == Renderer::D3D11) return "Direct3D 11";
    return r == Renderer::Vulkan ? "Vulkan" : "Direct3D 12";
}
Renderer DefaultRenderer();  // Vulkan on Wine and Proton, Direct3D 12 where it runs, else Direct3D 11
inline constexpr uint32_t kFpsCapRefresh = 1;  // fps_cap: the monitor's refresh rate
inline constexpr int kPorts = 4;
// the console's language ids, as XGetLanguage returns them
enum Language : uint32_t {
    kEnglish = 1, kJapanese, kGerman, kFrench, kSpanish, kItalian, kKorean, kChineseTraditional, kPortuguese,
    kChineseSimplified, kPolish, kRussian
};

// what a player's controller port has plugged in: the keyboard and mouse, a controller, or both
struct Port {
    bool keyboard = false;
    int pad = -1;  // controller slot 0-3, -1 for none
};

struct Settings {
    DisplayMode display_mode = DisplayMode::Borderless;
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    AspectRatio aspect_ratio = AspectRatio::Original;
    uint32_t fov_percent = 100;
    uint32_t render_percent = 100;   // of the output height
    uint32_t fps_cap = kFpsCapRefresh;  // 0 unlimited, kFpsCapRefresh the monitor's refresh rate
    bool vsync = true;
    Renderer renderer = DefaultRenderer();  // one that fails to start, or loses the GPU, gives way to the others
    uint32_t aniso = 0;              // forced on every texture in place of the game's, 0 off
    uint32_t msaa = 0;               // samples of the title's multisampled targets, 0 off
    bool async_shaders = true;       // a draw whose shaders are still being built is skipped; settings file only
    bool custom_textures = true;     // images in textures\replacement\ beside the exe replace the game's
    bool dump_textures = false;      // each texture once into textures\dumps\ beside the exe
    uint32_t texture_dump_format = 0;  // 0 PNG, 1 DDS
    uint32_t audio_output = 0;         // persisted audio::kOutput* mode
    bool pause_on_focus_loss = true;   // the game and its sound stop while the window is in the background
    uint32_t language = 0;             // 0 the Windows display language when the game has it, else a Language
    std::string join_ip;                   // system link: a host past the LAN the session search also asks
    std::string microphone;                // the headset's recording device by name, empty the system default
    bool push_to_talk = false;             // the headset records only while GameInfo::talk_key is held
    Port players[kPorts] = {{true, 0}, {false, 1}, {false, 2}, {false, 3}};  // guest ports 0 to 3
};

Settings& Get();
void Load();
#ifdef _WIN32
void ApplyLaunchRenderer(const wchar_t* command_line);
#endif
bool Save(std::string* error = nullptr, bool keep_renderer = false);
// During a display preview, Save queues a request without writing tentative settings.
// Ending deferral returns whether a queued request needs saving after keep or rollback.
bool SetSaveDeferred(bool deferred);
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();
Mode CachedOutput();  // Output for every frame: looked up again only when the setting or the window's monitor changes
float RenderScale(uint32_t guest_height);
#ifdef _WIN32
float D3D12RenderScale(uint32_t guest_height, Mode swap);
#endif
// the Language a language setting gives: one GameInfo::languages has, else English
uint32_t ResolveLanguage(uint32_t setting);
// the language setting as this run started, resolved: the console's language, which titles read at boot
uint32_t BootLanguage();
// The title retains its 720p TV mode and canvas when the world view widens.
bool Widescreen();
inline constexpr float kOriginalAspect = 16.f / 9;
float RefreshPresentationAspect();  // Renderer only, once at the frame boundary.
float PresentationAspect();         // Camera, overlay and pointer share that snapshot.
struct Viewport { float x, y, width, height; };
inline Viewport FitAspect(float width, float height, float aspect) {
    if (!(width > 0 && height > 0 && aspect > 0) ||
        !std::isfinite(width) || !std::isfinite(height) || !std::isfinite(aspect)) return {};
    const float w = (std::min)(width, height * aspect), h = w / aspect;
    return {(width - w) * .5f, (height - h) * .5f, w, h};
}
inline Viewport GuestViewport(float width, float height) {
    const auto frame = FitAspect(width, height, PresentationAspect());
    const float w = frame.height * kOriginalAspect;
    return {(width - w) * .5f, frame.y, w, frame.height};
}

std::filesystem::path ExeDir();
// the game in assets (game_files.cpp): its folder and this executable's xex, from the extracted files or a disc
// image (.iso), which it mounts as game:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xex;
    std::vector<uint8_t> update;  // a title update package the config names, when assets holds one
    const char* config = nullptr;  // a release's config, null for the xex this executable was made from
};
bool FindGame(GameFiles& game);
std::string Sha1(const std::vector<uint8_t>& data);  // lower case hex
// the recompiled code, <exe>.dll, built from the game in assets when missing or out of date (game_code.cpp) and
// loaded; false after telling the player why the game cannot start, or when they chose not to start it yet
bool PrepareGameCode(const GameFiles& game);
// a launch question in the first start window's look: the heading over a button per choice, a controller's A, X and
// Y on the first three; the index picked, -1 when the player closed it
int Choose(const wchar_t* heading, const std::vector<std::wstring>& choices);
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
void* Window();  // HWND
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// switching images (handover.cpp): the old process keeps its window and display mode on screen until the new one
// has drawn, then exits; the new one's window stays hidden until then
[[noreturn]] void HandOver(const std::filesystem::path& exe);  // any thread: starts exe, exits once it has drawn
void HoldHandedFrame();  // window thread, at launch: notes a handover, the game window starts hidden
bool HandingOver();
void HandoverSwap();     // each Swap: opens the game window once the title has drawn, lets the old instance go

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();

// what the game repo defines once
// the first start compiler window's colours as 0xFFRRGGBB, the game's F10 menu ones; 0 keeps the default
struct WindowColours {
    uint32_t background = 0;
    uint32_t text = 0;
    uint32_t dim = 0;
    uint32_t bar_empty = 0;
    uint32_t bar_full = 0;
    uint32_t lit_text = 0;  // a lit button's label; 0 is the background colour
};
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
// another release of the game the executable runs: its xex, that xex's SHA-1, the config it builds from (one with
// [xex] release_of), its name when the player picks between it and the game, and its folder beside assets
struct Release {
    const char* xex;
    const char* sha1;
    const char* config;
    const wchar_t* name;
    const char* folder;
};
using DirectVertexBounds = gpu::VertexStreamBounds (*)(const gpu::State&, const gpu::DrawArgs&,
                                                       std::span<gpu::StreamFetch>, std::span<uint8_t> float_banks);
struct VertexCapture {
    bool reuse_fenced_vertices = false;
    DirectVertexBounds direct_bounds = nullptr;
    bool wide_span_comparisons = false;
    bool track_span_writes = false;
};
using SelectVertexCapture = VertexCapture (*)(Renderer);
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xex file name, executable name
    std::vector<Release> releases;
    std::vector<Option> options;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad, bool consume);  // state read consumes edges; connectivity probes do not
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    bool (*talk_key)();            // any thread: the game's push to talk key is held
    bool voice_headset = true;     // expose a headset only for supported voice formats
    WindowColours compiler_colours{};
    std::vector<uint32_t> languages;  // the Language ids the game ships, English alone when empty
    // Optional per-title storage selection before boot; false reports an error without starting the guest.
    bool (*data_dir)(const std::filesystem::path& portable, std::filesystem::path& selected, std::string& error) = nullptr;
    bool (*input_captured)() = nullptr;  // host menu owns input; controller connectivity stays intact
    uint32_t (*frame_limit)(uint32_t cap) = nullptr;  // optional title limit after resolving display refresh; zero means unlimited
    // After the native lock: false skips only host CPU feedback registration, never the lock or its outputs.
    bool (*texture_readback)(uint32_t caller, uint32_t texture, uint32_t level, uint32_t flags) = nullptr;
    bool reuse_tiled_vertices = false;  // title-tested default for owned capture and parent-scoped vertex uploads
    std::vector<const char*> preload_files;  // read-only guest assets to warm through the mounted filesystem, in order
    bool prepare_worker_uploads = false; // prepare a bounded supply of D3D12 worker upload buffers
    // Guest resolve destination format, and whether the title also resolves a multisampled source to it.
    std::vector<std::pair<uint8_t, bool>> prewarm_resolve_formats;
    // Enumerate shipped shader microcode in host word order for the renderer's learned variants.
    void (*prewarm_shader_archives)(const std::function<void(bool vertex, const uint32_t*, size_t)>&) = nullptr;
    // Optional title-specific draw options for a fresh renderer cache.
    void (*seed_shader_variants)(gpu::VariantWarmup&) = nullptr;
    // Identifies a title's verified depth/normal shaders, attachments and tile layout.
    bool (*shared_depth_normal)(const gpu::State&, std::span<const gpu::Rect, 2>) = nullptr;
    const gpu::WorldLayout* world_layout = nullptr;
    bool (*packed_vertex_key)(uint64_t) = nullptr;
    bool (*outside_rigid_tile)(const gpu::State&, const gpu::DrawArgs&, const gpu::DrawConstants&,
                               uint32_t min, uint32_t max) = nullptr;
    // Opt a verified depth-tested draw into depth writes in the host pipeline.
    bool (*force_depth_write)(const gpu::State&, const gpu::DrawArgs&) = nullptr;
    // Guest microcode hashes identify a verified opaque draw sensitive to alpha interpolation rounding.
    bool (*opaque_alpha_roundoff)(uint64_t vs, uint64_t ps, uint32_t count) = nullptr;
    SelectVertexCapture vertex_capture = nullptr;  // title defaults for the renderer that actually started
    bool native_strip16 = false;  // preserve 16-bit indices for restart-enabled strips
    uint32_t (*shadow_resolution)() = nullptr;  // physical side requested at a frame boundary (0 = automatic)
    uint32_t (*shadow_map_side)(const gpu::State&) = nullptr;  // guest side of a verified shadow producer/resolve
    bool (*native_color_target)(const gpu::State&) = nullptr;  // RT0 is a fixed-size data grid, including its resolve
    // A title may reinterpret a verified all-zero color clear as depth/stencil at a different EDRAM layout.
    bool (*zero_depth_alias)(const gpu::State&, const gpu::Rect&, gpu::Surface&, uint32_t& height) = nullptr;
    // Optional UI pass. The title owns the verified shader pairs and texture signatures.
    bool (*hd_ui)() = nullptr;
    bool (*ui_pair)(uint64_t, uint64_t) = nullptr;
    bool (*ui_shader)(uint64_t, std::string&) = nullptr;
    bool (*ui_candidate)(const xenos::TextureFetch&) = nullptr;
    bool (*ui_texture)(const gpu::texturedumper::Image&, gpu::texturedumper::Image&) = nullptr;
    void (*shutdown)() = nullptr;
    // Guest may replace these texture bytes between present and the next bind.
    bool (*defer_texture_hash)(const xenos::TextureFetch&) = nullptr;
    // Title-verified interface and video draws on the final composition target.
    DrawPlacement (*draw_placement)(const gpu::State&, const gpu::DrawArgs&, uint32_t width, uint32_t height) = nullptr;
    int (*prepare_shaders)(const std::filesystem::path&) = nullptr;
    void (*before_swap)() = nullptr;  // guest thread, outside the graphics lock
};
extern const GameInfo kGame;

// sleeps out the rest of the frame for the fps cap
void Pace();
// each Swap: waits while the window is in the background or minimized, with the guest's clocks and sound stopped
void WaitWhileUnfocused();

}  // namespace app
