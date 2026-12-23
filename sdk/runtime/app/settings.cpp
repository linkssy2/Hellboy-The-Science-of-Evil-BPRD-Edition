// the settings file beside the exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#include <shellapi.h>
#else
#include "app/host_window.h"
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <string>
#include <utility>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "audio/xaudio2.h"
#include "core/log.h"
#include "gpu/backend.h"

namespace app {

namespace {

const char* kModes[] = {"fullscreen", "borderless", "windowed"};
const char* kRenderers[] = {"d3d11", "d3d12", "vulkan"};  // by Renderer
bool save_deferred = false, save_pending = false;  // UiLock
bool launch_renderer = false;
std::atomic<float> presentation_aspect{kOriginalAspect};

std::filesystem::path File() { return ExeDir() / kGame.settings; }

#ifdef _WIN32
bool deck_launch = false;
bool OnWine() { return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr; }
#endif

// "keyboard", "controllerN", both joined by '+', or "none"
std::string PortName(const Port& p) {
    std::string name = p.keyboard ? "keyboard" : "";
    if (p.pad >= 0) name += (name.empty() ? "controller" : "+controller") + std::to_string(p.pad + 1);
    return name.empty() ? "none" : name;
}

// the Windows display language as a console one, English for one the console lacks
uint32_t SystemLanguage() {
#ifdef _WIN32
    LANGID id = GetUserDefaultUILanguage();
    switch (PRIMARYLANGID(id)) {
        case LANG_JAPANESE: return kJapanese;
        case LANG_GERMAN: return kGerman;
        case LANG_FRENCH: return kFrench;
        case LANG_SPANISH: return kSpanish;
        case LANG_ITALIAN: return kItalian;
        case LANG_KOREAN: return kKorean;
        case LANG_PORTUGUESE: return kPortuguese;
        case LANG_POLISH: return kPolish;
        case LANG_RUSSIAN: return kRussian;
        case LANG_CHINESE: {
            WORD sub = SUBLANGID(id);
            bool simplified = sub == SUBLANG_CHINESE_SIMPLIFIED || sub == SUBLANG_CHINESE_SINGAPORE;
            return simplified ? kChineseSimplified : kChineseTraditional;
        }
        default: return kEnglish;
    }
#else
    int count = 0;
    SDL_Locale** locales = SDL_GetPreferredLocales(&count);
    uint32_t result = kEnglish;
    if (locales && count && locales[0]->language) {
        std::string_view code(locales[0]->language);
        constexpr std::string_view languages[] = {"", "en", "ja", "de", "fr", "es", "it", "ko", "zh", "pt", "", "pl", "ru"};
        for (uint32_t i = 1; i < std::size(languages); ++i)
            if (code == languages[i]) result = i;
        if (code == "zh" && locales[0]->country) {
            std::string_view region(locales[0]->country);
            if (region == "CN" || region == "SG") result = kChineseSimplified;
        }
    }
    SDL_free(locales);
    return result;
#endif
}

Port ParsePort(const std::string& name, Port fallback) {
    Port p;
    p.keyboard = name.find("keyboard") != std::string::npos;
    if (size_t at = name.find("controller"); at != std::string::npos && at + 10 < name.size()) {
        int n = name[at + 10] - '0';  // the digit after "controller"
        if (n >= 1 && n <= kPorts) p.pad = n - 1;
    }
    return p.keyboard || p.pad >= 0 || name == "none" ? p : fallback;
}

std::string PlayerKey(int port) { return "player" + std::to_string(port + 1); }

// a device sits on one port only, the first that names it; player 1 drives single player, so never empty
void LoadPlayers(const toml::table& t, Settings& s) {
    Port read[kPorts];
    for (int i = 0; i < kPorts; i++) {
        std::string name = t[PlayerKey(i)].value_or(PortName(s.players[i]));
        read[i] = ParsePort(name, s.players[i]);
    }
    for (int i = 0; i < kPorts; i++) {
        for (int j = 0; j < i; j++) {
            if (read[j].keyboard) read[i].keyboard = false;
            if (read[j].pad == read[i].pad) read[i].pad = -1;
        }
    }
    for (int i = 1; i < kPorts && !read[0].keyboard && read[0].pad < 0; i++) std::swap(read[0], read[i]);
    std::copy(std::begin(read), std::end(read), s.players);
}

}  // namespace

Settings& Get() {
    static Settings s;
    return s;
}

Renderer DefaultRenderer() {
#ifdef _WIN32
    if (OnWine() && gpu::Supported(Renderer::Vulkan)) return Renderer::Vulkan;
    return gpu::Supported(Renderer::D3D12) ? Renderer::D3D12 : Renderer::D3D11;
#else
    return Renderer::Vulkan;
#endif
}

#ifdef _WIN32
void ApplyLaunchRenderer(const wchar_t* command_line) {
    int count = 0;
    auto args = CommandLineToArgvW(command_line, &count);
    if (!args) return;
    deck_launch = std::any_of(args + 1, args + count, [](const wchar_t* arg) { return !std::wcscmp(arg, L"--deck"); });
    for (int i = 1; i < count; ++i) {
        if (std::wcscmp(args[i], L"--renderer")) continue;
        const wchar_t* value = i + 1 < count ? args[i + 1] : L"";
        Renderer requested;
        if (!std::wcscmp(value, L"d3d11")) requested = Renderer::D3D11;
        else if (!std::wcscmp(value, L"d3d12")) requested = Renderer::D3D12;
        else if (!std::wcscmp(value, L"vulkan")) requested = Renderer::Vulkan;
        else {
            LOGE("Renderer: --renderer expects d3d11, d3d12 or vulkan");
            break;
        }
        if (gpu::Renderer(requested) == requested && gpu::Supported(requested)) {
            Get().renderer = requested;
            launch_renderer = true;
            LOGR("Renderer: requested %s for this launch", RendererName(requested));
        } else {
            LOGE("Renderer: %s unavailable, keeping configured renderer", RendererName(requested));
        }
        break;
    }
    LocalFree(args);
}
#endif

void Load() {
    launch_renderer = false;
    Settings& s = Get();
    toml::table t;
    try {
        t = toml::parse_file(File().string());
    } catch (...) {
        return;
    }
    std::string mode = t["display_mode"].value_or(std::string(kModes[uint32_t(s.display_mode)]));
    for (uint32_t i = 0; i < 3; i++)
        if (mode == kModes[i]) s.display_mode = DisplayMode(i);
    s.width = t["width"].value_or(s.width);
    s.height = t["height"].value_or(s.height);
    const auto aspect = t["aspect_ratio"].value_exact<int64_t>().value_or(0);
    s.aspect_ratio = aspect >= 0 && aspect <= int64_t(AspectRatio::Ratio32x9)
                       ? AspectRatio(aspect) : AspectRatio::Original;
    const auto fov = t["fov_percent"].value_exact<int64_t>().value_or(100);
    s.fov_percent = fov >= 75 && fov <= 125 && fov % 5 == 0 ? uint32_t(fov) : 100;
    s.render_percent = t["render_percent"].value_or(s.render_percent);
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    s.vsync = t["vsync"].value_or(s.vsync);
#ifdef _WIN32
    std::string renderer = t["renderer"].value_or(std::string(kRenderers[uint32_t(s.renderer)]));
    for (uint32_t i = 0; i < 3; i++)
        if (renderer == kRenderers[i]) s.renderer = Renderer(i);
#endif
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    s.msaa = t["msaa"].value_or(s.msaa);
    s.async_shaders = t["async_shaders"].value_or(s.async_shaders);
    s.custom_textures = t["custom_textures"].value_or(s.custom_textures);
    s.dump_textures = t["dump_textures"].value_or(s.dump_textures);
    s.texture_dump_format = std::min(t["texture_dump_format"].value_or(s.texture_dump_format), 1u);
    s.join_ip = t["join_ip"].value_or(s.join_ip);
    s.microphone = t["microphone"].value_or(s.microphone);
    s.push_to_talk = t["push_to_talk"].value_or(s.push_to_talk);
    LoadPlayers(t, s);
    s.audio_output = t["audio_output"].value_or(s.audio_output);
    if (s.audio_output > audio::kOutputSurround71) s.audio_output = audio::kOutputAuto;
    s.pause_on_focus_loss = t["pause_on_focus_loss"].value_or(s.pause_on_focus_loss);
    s.language = std::min(t["language"].value_or(s.language), uint32_t(kRussian));
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
    audio::SetOutputMode(s.audio_output);
}

namespace {

toml::table Table() {
    const Settings& s = Get();
    toml::table t{{"display_mode", kModes[uint32_t(s.display_mode)]},
                  {"width", int64_t(s.width)},
                  {"height", int64_t(s.height)},
                  {"aspect_ratio", int64_t(s.aspect_ratio)},
                  {"fov_percent", int64_t(s.fov_percent)},
                  {"render_percent", int64_t(s.render_percent)},
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"vsync", s.vsync},
                  {"renderer", kRenderers[uint32_t(s.renderer)]},
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"msaa", int64_t(s.msaa)},
                  {"async_shaders", s.async_shaders},
                  {"custom_textures", s.custom_textures},
                  {"dump_textures", s.dump_textures},
                  {"texture_dump_format", int64_t(s.texture_dump_format)},
                  {"join_ip", s.join_ip},
                  {"microphone", s.microphone},
                  {"push_to_talk", s.push_to_talk},
                  {"audio_output", int64_t(s.audio_output)},
                  {"pause_on_focus_loss", s.pause_on_focus_loss},
                  {"language", int64_t(s.language)}};
    for (int i = 0; i < kPorts; i++) t.insert(PlayerKey(i), PortName(s.players[i]));
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    if (kGame.save) kGame.save(&t);
    return t;
}

}  // namespace

bool SetSaveDeferred(bool deferred) {
    std::lock_guard lock(UiLock());
    save_deferred = deferred;
    return !deferred && std::exchange(save_pending, false);
}

bool Save(std::string* error, bool keep_renderer) {
    std::lock_guard lock(UiLock());
    if (error) error->clear();
    if (save_deferred) {
        save_pending = true;
        return true;
    }
    const auto file = File();
#ifdef _WIN32
    const auto temporary = std::filesystem::path(file.wstring() + L".tmp." + std::to_wstring(GetCurrentProcessId()));
#else
    const auto temporary = std::filesystem::path(file.string() + ".tmp." + std::to_string(getpid()));
#endif
    try {
        toml::table contents;
        if (std::filesystem::exists(file)) contents = toml::parse_file(file.string());
        // Preserve unknown settings, including future title-owned fields.
        auto merge = [](auto&& self, toml::table& into, const toml::table& from) -> void {
            for (auto&& [key, value] : from) {
                if (auto source = value.as_table(); source && into[key].is_table()) self(self, *into[key].as_table(), *source);
                else into.insert_or_assign(key, value);
            }
        };
        auto settings = Table();
        // A launch choice and any automatic fallback are temporary until an explicit Keep.
        if (launch_renderer && !keep_renderer) settings.erase("renderer");
        merge(merge, contents, settings);
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << contents << '\n';
        output.flush();
        if (!output) throw std::runtime_error("write or flush failed");
        output.close();
        if (!output) throw std::runtime_error("close failed");
#ifdef _WIN32
        if (!MoveFileExW(temporary.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::runtime_error("atomic replacement failed (Windows error " + std::to_string(GetLastError()) + ")");
#else
        std::filesystem::rename(temporary, file);
#endif
        if (keep_renderer) launch_renderer = false;
        return true;
    } catch (const std::exception& failure) {
        std::error_code ignored;
        std::filesystem::remove(temporary, ignored);
        const std::string message = "Could not save settings: " + std::string(failure.what());
        if (error) *error = message;
        LOGE("%s", message.c_str());
        return false;
    }
}

void LogSettings() {
    std::ostringstream text;
    text << Table();
    std::istringstream lines(text.str());
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

Mode Desktop() {
#ifdef _WIN32
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm))
        return {dm.dmPelsWidth, dm.dmPelsHeight};
    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
#else
    return HostDesktop();
#endif
}

Mode Output() {
    const Settings& s = Get();
    if (s.width && s.height) return {s.width, s.height};
    return Desktop();
}

bool Widescreen() {
    // Changing the guest TV mode on the fly would invalidate the title's 720p tile layout.
    return true;
}

float PresentationAspect() {
    return presentation_aspect.load(std::memory_order_relaxed);
}

float RefreshPresentationAspect() {
    // Guest projection hooks can run many times per frame. Keep the monitor
    // query and settings lock on the renderer, outside all draw/worker calls.
    std::lock_guard lock(UiLock());
    float aspect = kOriginalAspect;
    switch (Get().aspect_ratio) {
    case AspectRatio::Display: {
        const Mode out = CachedOutput();
        if (out.height) aspect = std::clamp(float(out.width) / out.height, kOriginalAspect, 32.f / 9);
        break;
    }
    case AspectRatio::Ratio21x9: aspect = 21.f / 9; break;
    case AspectRatio::Ratio32x9: aspect = 32.f / 9; break;
    default: break;
    }
    presentation_aspect.store(aspect, std::memory_order_relaxed);
    return aspect;
}

// Output for every frame: the desktop mode lookup reads the registry, so it runs again only when the resolution
// setting or the window's monitor changes
Mode CachedOutput() {
#ifdef _WIN32
    struct Key {
        uint32_t width;
        uint32_t height;
        HMONITOR monitor;
        bool operator==(const Key&) const = default;
    };
    static std::mutex lock;
    static Key key{};
    static Mode mode{};
    const Settings& s = Get();
    Key now{s.width, s.height, MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY)};
    std::lock_guard<std::mutex> guard(lock);
    if (!(now == key) || !mode.height) {
        key = now;
        mode = Output();
    }
    return mode;
#else
    return Output();
#endif
}

static float ScaleToHeight(uint32_t guest_height, uint32_t output_height) {
    float h = output_height * (Get().render_percent / 100.0f);
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}

float RenderScale(uint32_t guest_height) {
    return ScaleToHeight(guest_height, CachedOutput().height);
}

#ifdef _WIN32
float D3D12RenderScale(uint32_t guest_height, Mode swap) {
    const Mode output = CachedOutput();
    // On the handheld panel BlitToSwap fits the 16:9 game into 1280x720.
    if (deck_launch && swap.width == 1280 && swap.height == 800 &&
        output.width == 1280 && output.height == 800 && Widescreen())
        return ScaleToHeight(guest_height, 720);
    return ScaleToHeight(guest_height, output.height);
}
#endif

uint32_t ResolveLanguage(uint32_t setting) {
    uint32_t language = setting ? setting : SystemLanguage();
    const std::vector<uint32_t>& shipped = kGame.languages;
    return std::find(shipped.begin(), shipped.end(), language) != shipped.end() ? language : uint32_t(kEnglish);
}

uint32_t BootLanguage() {
    static const uint32_t language = ResolveLanguage(Get().language);
    return language;
}

}  // namespace app
