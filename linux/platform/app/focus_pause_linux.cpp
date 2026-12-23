#include "app/app.h"
#include "app/host_window.h"
#include "audio/xaudio2.h"
#include "kernel/kernel.h"
#include "xam/xam.h"
#include <chrono>
#include <atomic>
#include <thread>
namespace app {
namespace {
std::atomic<bool> focus_seen{false};
bool ShouldPause(){
    auto* w=static_cast<HostWindow>(Window());
    if(!w || !Visible(w))return false;
    const bool focused=FocusedWindow()==w&&!Minimized(w);
    if(focused)focus_seen.store(true,std::memory_order_relaxed);
    // Wayland cannot focus an unmapped window: let the first buffers present.
    return focus_seen.load(std::memory_order_relaxed)&&Get().pause_on_focus_loss&&!xam::InNetSession()&&!focused;
}
}
void WaitWhileUnfocused(){
    if(!ShouldPause())return;
    audio::SetPaused(true);kernel::HoldGuestTime(true);
    while(ShouldPause())std::this_thread::sleep_for(std::chrono::milliseconds(20));
    kernel::HoldGuestTime(false);audio::SetPaused(false);
}
}
