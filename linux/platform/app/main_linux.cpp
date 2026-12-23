// Native SDL host. All window/event operations stay on this thread; guest code
// sees cached focus/size state and posts requests through SDL's event queue.
#include "app/app.h"
#include "app/host_window.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include <imgui.h>
#include <png.h>
#include <backends/imgui_impl_sdl3.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <codecvt>
#include <cstdio>
#include <cstring>
#include <locale>
#include <thread>
#include <unistd.h>

namespace app {
namespace {
SDL_Window* window=nullptr;
uint32_t request_event=0;
std::atomic<uint64_t> flags{0};
std::atomic<int> width{1280},height{720},pixel_width{1280},pixel_height{720},refresh{60};
int instance=0;
SDL_DisplayID current_display=0;
std::vector<Mode> display_modes;
std::atomic<uint64_t> desktop{(uint64_t(1280)<<32)|720};
constexpr uint32_t apply_display=WM_APP+1,open_window=WM_APP+2;
std::string Utf8(const wchar_t* text){return std::wstring_convert<std::codecvt_utf8<wchar_t>>{}.to_bytes(text?text:L"");}
void ObserveDesktop(SDL_DisplayID display) {
    if(const auto* mode=SDL_GetDesktopDisplayMode(display))desktop.store((uint64_t(uint32_t(mode->w))<<32)|uint32_t(mode->h));
}
void ObserveWindow() {
    flags.store(SDL_GetWindowFlags(window),std::memory_order_relaxed);
    int w=0,h=0;SDL_GetWindowSize(window,&w,&h);
    width.store(w,std::memory_order_relaxed);height.store(h,std::memory_order_relaxed);
    SDL_GetWindowSizeInPixels(window,&w,&h);pixel_width.store(w);pixel_height.store(h);
    if(const auto* mode=SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window)))
        refresh.store(std::max(0,int(mode->refresh_rate+.5f)),std::memory_order_relaxed);
    const auto display=SDL_GetDisplayForWindow(window);
    ObserveDesktop(display);
    if(display!=current_display) {
        current_display=display;display_modes.clear();int count=0;
        if(auto** modes=SDL_GetFullscreenDisplayModes(display,&count)) {
            for(int i=0;i<count;++i)if(modes[i]->w>=640&&modes[i]->h>=480) {
                Mode mode{uint32_t(modes[i]->w),uint32_t(modes[i]->h)};
                if(std::none_of(display_modes.begin(),display_modes.end(),[&](auto v){return v.width==mode.width&&v.height==mode.height;}))display_modes.push_back(mode);
            }
            SDL_free(modes);
        }
    }
}
void ApplyNow() {
    const auto& settings=Get();
    const auto out=Output();
    SDL_SetWindowFullscreen(window,false);
    SDL_SetWindowFullscreenMode(window,nullptr);
    if(settings.display_mode==DisplayMode::Windowed) {
        SDL_SetWindowBordered(window,true);
        SDL_SetWindowResizable(window,true);
        SDL_SetWindowSize(window,int(out.width),int(out.height));
        SDL_SetWindowPosition(window,SDL_WINDOWPOS_CENTERED,SDL_WINDOWPOS_CENTERED);
    } else {
        SDL_SetWindowBordered(window,false);
        if(settings.display_mode==DisplayMode::Fullscreen&&settings.width&&settings.height) {
            SDL_DisplayMode mode{};
            if(SDL_GetClosestFullscreenDisplayMode(SDL_GetDisplayForWindow(window),int(settings.width),int(settings.height),0,true,&mode))
                SDL_SetWindowFullscreenMode(window,&mode);
        }
        if(!SDL_SetWindowFullscreen(window,true))LOGE("display: fullscreen failed: %s",SDL_GetError());
    }
    ObserveWindow();
}
bool Message(uint32_t message,uintptr_t key=0,intptr_t value=0) {
    intptr_t result=0;
    return kGame.message&&kGame.message(window,message,key,value,&result);
}
intptr_t Point(float x,float y){return intptr_t(uint16_t(int(x)))|(intptr_t(uint16_t(int(y)))<<16);}
void Error(const char* text){LOGE("%s",text);SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR,"Hellboy",text,window);}
}

std::filesystem::path ExeDir() {
    std::vector<char> bytes(4096);
    for(;;) {
        auto n=readlink("/proc/self/exe",bytes.data(),bytes.size());
        if(n<0)return std::filesystem::current_path();
        if(size_t(n)<bytes.size())return std::filesystem::path(std::string(bytes.data(),size_t(n))).parent_path();
        bytes.resize(bytes.size()*2);
    }
}
int Instance(){return instance;}
void* Window(){return window;}
std::recursive_mutex& UiLock(){static std::recursive_mutex mutex;return mutex;}
HostWindow FocusedWindow(){return(flags.load(std::memory_order_relaxed)&SDL_WINDOW_INPUT_FOCUS)?window:nullptr;}
bool Visible(HostWindow w){return w&&w==window&&!(flags.load(std::memory_order_relaxed)&SDL_WINDOW_HIDDEN);}
bool Minimized(HostWindow w){return w&&w==window&&(flags.load(std::memory_order_relaxed)&SDL_WINDOW_MINIMIZED);}
bool ClientRect(HostWindow w,HostRect* r){if(!w||w!=window||!r)return false;*r={0,0,width.load(),height.load()};return true;}
void HostDrawableSize(int& w,int& h){w=pixel_width.load();h=pixel_height.load();}
std::vector<Mode> HostDisplayModes(){return display_modes;}
Mode HostDesktop(){const auto value=desktop.load();return {uint32_t(value>>32),uint32_t(value)};}
bool PostHostMessage(HostWindow w,uint32_t message,uintptr_t key,intptr_t value) {
    if(!w||w!=window||!request_event)return false;
    SDL_Event e{};e.type=request_event;e.user.code=int32_t(message);
    e.user.data1=reinterpret_cast<void*>(key);e.user.data2=reinterpret_cast<void*>(value);
    return SDL_PushEvent(&e);
}
void ApplyDisplay(){PostHostMessage(window,apply_display,0,0);}
void OpenGameWindow(bool apply){PostHostMessage(window,open_window,apply,0);}
// Linux launches through the artwork launcher; the game window is available from
// boot so native loading screens own startup presentation.
void SplashFirstFrame(){}
void HandoverSwap(){}
[[noreturn]] void HandOver(const std::filesystem::path& exe) {
    logx::Flush();
    const auto number=std::to_string(instance);
    execl(exe.c_str(),exe.filename().c_str(),"--relaunched","--instance",number.c_str(),nullptr);
    LOGE("Could not relaunch %s: %s",exe.c_str(),std::strerror(errno));
    kernel::Shutdown(1);
}
void Pace() {
    using Clock=std::chrono::steady_clock;static auto next=Clock::now();
    auto cap=Get().fps_cap;if(cap==kFpsCapRefresh)cap=uint32_t(refresh.load());
    if(kGame.frame_limit)cap=kGame.frame_limit(cap);
    const auto now=Clock::now();if(!cap){next=now;return;}
    const auto period=std::chrono::nanoseconds(1000000000ull/cap);next+=period;
    if(next<now-period)next=now;
    if(next>now)std::this_thread::sleep_until(next);
}

void HostPresented() {
    static uint64_t count=0;
    if (++count==1 || count==300) LOGR("Vulkan: presented %llu frames",static_cast<unsigned long long>(count));
}
void HostUiNewFrame() {
    using Clock=std::chrono::steady_clock;static auto previous=Clock::now();
    const auto now=Clock::now();auto& io=ImGui::GetIO();
    io.DeltaTime=std::max(0.000001f,std::chrono::duration<float>(now-previous).count());previous=now;
    const int w=width.load(),h=height.load();
    io.DisplaySize=Minimized(window)?ImVec2(0,0):ImVec2(float(w),float(h));
    io.DisplayFramebufferScale={w>0?float(pixel_width.load())/w:1.f,h>0?float(pixel_height.load())/h:1.f};
}
}

int main(int argc,char** argv) {
    if(argc==2 && !std::strcmp(argv[1],"--prepare-shaders")) {
        // Setup runs before a window, display or Vulkan driver is needed.
        logx::Init(app::ExeDir()/"logs","shader-preparation");
        return app::kGame.prepare_shaders(app::ExeDir());
    }
    if(argc==2 && !std::strcmp(argv[1],"--check")) {
        app::GameFiles game;
        if(!app::FindGame(game) || !app::PrepareGameCode(game)) return 1;
        std::printf("Hellboy native host loaded %s.\n","default.xex");
        return 0;
    }
    bool relaunched=false;
    for(int i=1;i<argc;++i) {
        if(!std::strcmp(argv[i],"--relaunched"))relaunched=true;
        else if(!std::strcmp(argv[i],"--instance")&&i+1<argc&&
                argv[i+1][0]>='0'&&argv[i+1][0]<='8'&&!argv[i+1][1]) {
            app::instance=argv[++i][0]-'0';
        } else {
            std::fputs("Expected Hellboy [--instance 0-8 | --check | --prepare-shaders].\n",stderr);
            return 2;
        }
    }
    auto log=std::string(app::kGame.log);if(app::Instance()>1)log+="-"+std::to_string(app::Instance());
    logx::Init(app::ExeDir()/"logs",log,relaunched);
    if(!SDL_Init(SDL_INIT_VIDEO|SDL_INIT_EVENTS)){LOGE("SDL: %s",SDL_GetError());return 1;}
    app::ObserveDesktop(SDL_GetPrimaryDisplay());
    app::Load();
    app::Get().renderer=app::Renderer::Vulkan;
    if(app::kGame.init)app::kGame.init();
    app::GameFiles game;if(!app::FindGame(game)||!app::PrepareGameCode(game))return 1;
    const auto title=app::Utf8(app::kGame.title);
    app::window=SDL_CreateWindow(title.c_str(),1280,720,SDL_WINDOW_VULKAN|SDL_WINDOW_RESIZABLE|SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if(!app::window){LOGE("SDL window: %s",SDL_GetError());return 1;}
    png_image icon{};
    icon.version = PNG_IMAGE_VERSION;
    if (png_image_begin_read_from_file(&icon, (app::ExeDir() / "linux/Hellboy.png").c_str())) {
        icon.format = PNG_FORMAT_RGBA;
        unsigned char pixels[256 * 256 * 4];
        if (icon.width && icon.width <= 256 && icon.width == icon.height &&
            png_image_finish_read(&icon, nullptr, pixels, 0, nullptr)) {
            if (auto* surface = SDL_CreateSurfaceFrom(icon.width, icon.height, SDL_PIXELFORMAT_RGBA32, pixels, icon.width * 4)) {
                SDL_SetWindowIcon(app::window, surface);
                SDL_DestroySurface(surface);
            }
        }
        png_image_free(&icon);
    }
    app::request_event=SDL_RegisterEvents(1);if(!app::request_event){app::Error(SDL_GetError());return 1;}
    app::ApplyNow();
    IMGUI_CHECKVERSION();ImGui::CreateContext();auto& io=ImGui::GetIO();io.IniFilename=nullptr;
    io.ConfigFlags|=ImGuiConfigFlags_NavEnableKeyboard|ImGuiConfigFlags_NavEnableGamepad;
    if(!ImGui_ImplSDL3_InitForVulkan(app::window)){app::Error("The native UI could not start.");return 1;}
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual,nullptr,0);
    input::Init();if(app::kGame.window)app::kGame.window(app::window);
    auto portable=app::ExeDir()/(app::Instance()>1?"hdd"+std::to_string(app::Instance()):"hdd"),data=portable;
    std::string message;
    if((app::kGame.data_dir && !app::kGame.data_dir(portable,data,message)) ||
       !kernel::Boot(game.xex,game.update,IMAGE_XEX,game.dir.string(),data.string(),&message)){
        if(message.empty())message="The game failed to start. Check the installation and error log.";
        app::Error(message.c_str());return 1;}
    bool running=true;
    while(running) {
        SDL_Event e{};
        if(SDL_WaitEventTimeout(&e,20))do {
            std::lock_guard lock(app::UiLock());
            ImGui_ImplSDL3_ProcessEvent(&e);
            if(e.type==SDL_EVENT_GAMEPAD_ADDED || e.type==SDL_EVENT_GAMEPAD_REMOVED)
                input::GamepadEvent(e.gdevice.which,e.type==SDL_EVENT_GAMEPAD_ADDED);

            if(e.type==app::request_event) {
                const auto message=uint32_t(e.user.code);const auto key=reinterpret_cast<uintptr_t>(e.user.data1);
                if(message==app::apply_display)app::ApplyNow();
                else if(message==app::open_window){if(key)app::ApplyNow();SDL_ShowWindow(app::window);app::ObserveWindow();}
                else if(message==WM_CLOSE)running=false;
                else app::Message(message,key,reinterpret_cast<intptr_t>(e.user.data2));
            } else if(e.type==SDL_EVENT_QUIT||e.type==SDL_EVENT_WINDOW_CLOSE_REQUESTED)running=false;
            else if(e.type>=SDL_EVENT_WINDOW_FIRST&&e.type<=SDL_EVENT_WINDOW_LAST) {
                app::ObserveWindow();
                switch(e.type) {
                case SDL_EVENT_WINDOW_FOCUS_LOST:app::Message(WM_KILLFOCUS);break;
                case SDL_EVENT_WINDOW_FOCUS_GAINED:app::Message(WM_SETFOCUS);break;
                case SDL_EVENT_WINDOW_MINIMIZED:case SDL_EVENT_WINDOW_HIDDEN:app::Message(WM_KILLFOCUS);break;
                case SDL_EVENT_WINDOW_RESIZED:case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:app::Message(WM_SIZE);break;
                case SDL_EVENT_WINDOW_MOVED:app::Message(WM_MOVE);break;
                case SDL_EVENT_WINDOW_MOUSE_LEAVE:app::Message(WM_MOUSELEAVE);break;
                default:break;
                }
            } else if(e.type==SDL_EVENT_KEY_DOWN||e.type==SDL_EVENT_KEY_UP) {
                const auto key=app::HostKey(e.key.key);if(!key)continue;
                input::NoteKey(e.type==SDL_EVENT_KEY_DOWN?WM_KEYDOWN:WM_KEYUP,key,e.key.repeat?intptr_t(1)<<30:0);
                app::Message(e.type==SDL_EVENT_KEY_DOWN?WM_KEYDOWN:WM_KEYUP,key,e.key.repeat?intptr_t(1)<<30:0);
            } else if(e.type==SDL_EVENT_MOUSE_MOTION) {
                // Relative motion is a synchronous pointer payload; it is consumed
                // before the SDL event goes out of scope, never queued as a pointer.
                const float delta[2]={e.motion.xrel,e.motion.yrel};
                app::Message(WM_INPUT,0,reinterpret_cast<intptr_t>(delta));
                app::Message(WM_MOUSEMOVE,(e.motion.state & SDL_BUTTON_LMASK) ? MK_LBUTTON : 0,app::Point(e.motion.x,e.motion.y));
            } else if(e.type==SDL_EVENT_MOUSE_BUTTON_DOWN||e.type==SDL_EVENT_MOUSE_BUTTON_UP) {
                const bool down=e.type==SDL_EVENT_MOUSE_BUTTON_DOWN;uint32_t message=0;uintptr_t key=0;
                switch(e.button.button){case SDL_BUTTON_LEFT:message=down?WM_LBUTTONDOWN:WM_LBUTTONUP;break;
                case SDL_BUTTON_RIGHT:message=down?WM_RBUTTONDOWN:WM_RBUTTONUP;break;case SDL_BUTTON_MIDDLE:message=down?WM_MBUTTONDOWN:WM_MBUTTONUP;break;
                case SDL_BUTTON_X1:case SDL_BUTTON_X2:message=down?WM_XBUTTONDOWN:WM_XBUTTONUP;key=uintptr_t(e.button.button==SDL_BUTTON_X1?1:2)<<16;break;}
                if(message)app::Message(message,key,app::Point(e.button.x,e.button.y));
            } else if(e.type==SDL_EVENT_MOUSE_WHEEL) {
                const float direction=e.wheel.direction==SDL_MOUSEWHEEL_FLIPPED?-1.f:1.f;
                app::Message(WM_MOUSEWHEEL,uintptr_t(uint16_t(int(e.wheel.y*direction*120)))<<16,app::Point(e.wheel.mouse_x,e.wheel.mouse_y));
            }
        }while(SDL_PollEvent(&e));
        {std::lock_guard lock(app::UiLock());ImGui_ImplSDL3_NewFrame();app::Message(WM_TIMER);}
    }
    {std::lock_guard lock(app::UiLock());app::Message(WM_DESTROY);}
    logx::Flush();kernel::Shutdown(0);
}
