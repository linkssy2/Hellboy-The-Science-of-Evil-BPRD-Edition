// The display side of the kernel the title's Direct3D calls: video modes, ring setup and the vertical blank interrupt.
// Nothing here drives hardware: the ring is never read and the interrupt is a host timer.
#include <atomic>
#include <array>
#include <chrono>
#include <mutex>
#include <thread>

#include "app/app.h"
#include "kernel/exports.h"

namespace kernel {

namespace {

constexpr uint32_t kRefreshHz = 60;
constexpr uint32_t kVerticalBlank = 0;  // interrupt source

std::atomic<uint32_t> g_interrupt{0};
std::atomic<uint32_t> g_interrupt_data{0};
std::once_flag g_vblank_started;
std::mutex g_system_lock;
std::array<uint8_t, 0x94> g_system_command{};
uint32_t g_gpu_identifier_address = 0;

// what the console reports: a widescreen HD set, else a 4:3 SD one
struct Display {
    uint32_t width;
    uint32_t height;
    bool wide;
};
Display CurrentDisplay() { return app::Widescreen() ? Display{1280, 720, true} : Display{640, 480, false}; }

void StartVerticalBlank() {
    StartHostThread("vertical blank", [](PPCContext& ctx) {
        auto next = std::chrono::steady_clock::now();
        for (;;) {
            next += std::chrono::nanoseconds(1000000000 / kRefreshHz);
            std::this_thread::sleep_until(next);
            uint32_t fn = g_interrupt.load();
            if (fn) CallGuest(ctx, fn, {kVerticalBlank, g_interrupt_data.load()});
        }
    });
}

}  // namespace

KERNEL_DATA(0x1BE, VdGlobalDevice, 4);
KERNEL_DATA(0x1C0, VdGpuClockInMHz, 4);
KERNEL_DATA(0x1C1, VdHSIOCalibrationLock, kCriticalSectionSize);

// (callback, data): the library's interrupt handler
KERNEL_EXPORT(0x1D5, VdSetGraphicsInterruptCallback) {
    g_interrupt_data = a[1];
    g_interrupt = a[0];
    if (a[0]) std::call_once(g_vblank_started, StartVerticalBlank);
    return 0;
}

// (mode): width, height, interlaced, widescreen, HD, refresh rate as a float, standard
KERNEL_EXPORT(0x1CA, VdQueryVideoMode) {
    constexpr uint32_t kModeBytes = 0x30;
    constexpr uint32_t kNtsc = 1;
    Display d = CurrentDisplay();
    uint32_t mode = a[0];
    std::memset(HostPtr(mode), 0, kModeBytes);
    W32(mode, d.width);
    W32(mode + 4, d.height);
    W32(mode + 0xC, d.wide);
    W32(mode + 0x10, d.wide);
    float hz = float(kRefreshHz);
    uint32_t bits;
    std::memcpy(&bits, &hz, 4);
    W32(mode + 0x14, bits);
    W32(mode + 0x18, kNtsc);
    return 0;
}

// bit 0 widescreen, bit 1 HD
KERNEL_EXPORT(0x1C9, VdQueryVideoFlags) { return CurrentDisplay().wide ? 3 : 0; }

// (info): the library reads the display width at 0x48 and 0x56 and its height at 0x4A
KERNEL_EXPORT(0x1BA, VdGetCurrentDisplayInformation) {
    constexpr uint32_t kInfoBytes = 0x58;
    Display d = CurrentDisplay();
    std::memset(HostPtr(a[0]), 0, kInfoBytes);
    W16(a[0] + 0x48, uint16_t(d.width));
    W16(a[0] + 0x4A, uint16_t(d.height));
    W16(a[0] + 0x56, uint16_t(d.width));
    return 0;
}

// (type, power): HDTV transfer selected by the native display-LUT builder.
KERNEL_EXPORT(0x1B9, VdGetCurrentDisplayGamma) {
    constexpr uint32_t kHdtvCurve = 2;
    float power = 2.2f;
    uint32_t bits;
    std::memcpy(&bits, &power, 4);
    W32(a[0], kHdtvCurve);
    W32(a[1], bits);
    return 0;
}

KERNEL_EXPORT(0x1C6, VdIsHSIOTrainingSucceeded) { return 1; }
KERNEL_EXPORT(0x1C2, VdInitializeEngines) { return 1; }
KERNEL_EXPORT(0x1DC, VdShutdownEngines) { return 0; }
KERNEL_EXPORT(0x1D3, VdSetDisplayMode) { return 0; }
KERNEL_EXPORT(0x1B4, VdEnableDisableClockGating) { return 0; }
KERNEL_EXPORT(0x1B1, VdCallGraphicsNotificationRoutines) { return 0; }
KERNEL_EXPORT(0x1C3, VdInitializeRingBuffer) { return 0; }
KERNEL_EXPORT(0x1B6, VdEnableRingBufferRPtrWriteBack) { return 0; }
KERNEL_EXPORT(0x1D9, VdSetSystemCommandBufferGpuIdentifierAddress) {
    std::lock_guard lock(g_system_lock);
    g_gpu_identifier_address = a[0];
    return kSuccess;
}
KERNEL_EXPORT(0x1C5, VdInitializeScalerCommandBuffer) { return 0; }
KERNEL_EXPORT(0x1C7, VdPersistDisplay) { return 0; }
KERNEL_EXPORT(0x268, VdInitializeEDRAM) { return 0; }
KERNEL_EXPORT(0x269, VdRetrainEDRAM) { return 0; }
KERNEL_EXPORT(0x26A, VdRetrainEDRAMWorker) { return 0; }

// libraries take the retail path (EDRAM retrain) from 0x10 up
KERNEL_EXPORT(0x1BC, VdGetGraphicsAsicID) { return 0x11; }
KERNEL_EXPORT(0x25B, VdSwap) { return 0; }

// The guest passes a stack descriptor with a command address and word count,
// followed by optional display fields. Keep a copy after the caller returns.
KERNEL_EXPORT(0x1D8, VdSetSystemCommandBuffer) {
    std::lock_guard lock(g_system_lock);
    if (a[0]) std::memcpy(g_system_command.data(), HostPtr(a[0]), g_system_command.size());
    else g_system_command.fill(0);
    return kSuccess;
}

KERNEL_EXPORT(0x1C8, VdQuerySystemCommandBuffer) {
    std::lock_guard lock(g_system_lock);
    // The title only probes with a null argument.
    if (a[0]) return kNotSupported;
    return ppc_ld32(g_system_command.data()) != 0;
}

// The swap caller uses the whole descriptor and a separate GPU identifier.
// The HLE renderer never submits this ring, so retain its current writeback value.
KERNEL_EXPORT(0x1BD, VdGetSystemCommandBuffer) {
    std::lock_guard lock(g_system_lock);
    if (a[0]) std::memcpy(HostPtr(a[0]), g_system_command.data(), g_system_command.size());
    if (a[1]) W32(a[1], g_gpu_identifier_address ? R32(g_gpu_identifier_address) : 0);
    return 0;
}

}  // namespace kernel
