// Low-level render clients submit a 256-sample, six-plane float frame alongside
// the XDK voice graph. Both paths use the same 48 kHz device and mixer clock.
#include "audio/render_driver.h"
#include "audio/xaudio2.h"
#include "kernel/exports.h"

#include <array>
#include <bit>
#include <cmath>
#include <mutex>

namespace audio {
namespace {

using namespace kernel;
constexpr uint32_t kInvalid = 0x80070057;
constexpr uint32_t kNoMemory = 0x8007000E;
constexpr uint32_t kDriverBase = 0x41550000;
constexpr uint32_t kSamples = 256;
using Frame = std::array<float, kChannels * kSamples>;

struct Client {
    std::recursive_mutex callback_lock;
    uint32_t callback = 0, context = 0;
    uint32_t changed = UINT32_MAX;
    uint32_t submitted = 0, processed = 0, dropped = 0;
    bool pending = false;
    Frame frame{};
    ~Client() { if (context) mem::FreeSystem(context); }
};

std::mutex driver_lock;
std::array<std::shared_ptr<Client>, 8> clients;
std::array<float, 32> volumes = [] {
    std::array<float, 32> v;
    v.fill(1.0f);
    return v;
}();

bool Mapped(uint32_t address, uint32_t bytes) {
    if (!address || bytes - 1 > UINT32_MAX - address) return false;
    for (uint64_t p = address & ~(mem::kPage - 1); p < uint64_t(address) + bytes; p += mem::kPage)
        if (!mem::IsCommitted(uint32_t(p))) return false;
    return true;
}

Client* FindClient(uint32_t handle) {
    uint32_t slot = handle - kDriverBase;
    return slot < clients.size() ? clients[slot].get() : nullptr;
}

}  // namespace

void MixRenderClients(PPCContext& ctx, float* output) {
    decltype(clients) snapshot;
    {
        std::lock_guard lock(driver_lock);
        snapshot = clients;
    }
    for (auto& client : snapshot) {
        if (!client) continue;
        // A callback may submit or unregister itself. Never enter guest code with driver_lock held.
        std::lock_guard callback(client->callback_lock);
        if (!client->callback) continue;
        CallGuest(ctx, client->callback, {client->context});
        std::lock_guard lock(driver_lock);
        if (!client->pending) continue;
        for (size_t i = 0; i < client->frame.size(); ++i) output[i] += client->frame[i];
        client->pending = false;
        ++client->processed;
    }
}

KERNEL_EXPORT(0x1F3, XAudioRegisterRenderDriverClient) {
    if (!Mapped(a[0], 8) || !Mapped(a[1], 4) || !R32(a[0])) return kInvalid;
    auto client = std::make_shared<Client>();
    client->callback = R32(a[0]);
    client->context = mem::AllocSystem(4);
    if (!client->context) return kNoMemory;
    W32(client->context, R32(a[0] + 4));
    {
        std::lock_guard lock(driver_lock);
        size_t i = 0;
        while (i < clients.size() && clients[i]) ++i;
        if (i == clients.size()) return kNoMemory;
        clients[i] = client;
        W32(a[1], kDriverBase + uint32_t(i));
    }
    EnsureMixer();
    return 0;
}

KERNEL_EXPORT(0x1F4, XAudioUnregisterRenderDriverClient) {
    std::shared_ptr<Client> client;
    {
        std::lock_guard lock(driver_lock);
        if (!FindClient(a[0])) return kInvalid;
        client = clients[a[0] - kDriverBase];
    }
    // Keep the handle reserved until any in-flight callback has finished submitting.
    std::lock_guard callback(client->callback_lock);
    std::lock_guard lock(driver_lock);
    auto& slot = clients[a[0] - kDriverBase];
    if (slot != client) return kInvalid;
    slot.reset();
    client->callback = 0;
    return 0;
}

KERNEL_EXPORT(0x1F5, XAudioSubmitRenderDriverFrame) {
    if (!Mapped(a[1], sizeof(Frame))) return kInvalid;
    std::lock_guard lock(driver_lock);
    Client* client = FindClient(a[0]);
    if (!client) return kInvalid;
    if (client->pending) ++client->dropped;
    for (uint32_t c = 0; c < kChannels; ++c) {
        for (uint32_t i = 0; i < kSamples; ++i) {
            float sample = std::bit_cast<float>(R32(a[1] + 4 * (c * kSamples + i)));
            client->frame[i * kChannels + c] = std::isfinite(sample) ? sample : 0;
        }
    }
    client->pending = true;
    ++client->submitted;
    return 0;
}

KERNEL_EXPORT(0x1F7, XAudioGetVoiceCategoryVolumeChangeMask) {
    if (!Mapped(a[1], 4)) return kInvalid;
    std::lock_guard lock(driver_lock);
    Client* client = FindClient(a[0]);
    if (!client) return kInvalid;
    W32(a[1], client->changed);
    client->changed = 0;
    return 0;
}

KERNEL_EXPORT(0x1F8, XAudioGetVoiceCategoryVolume) {
    if (a[0] >= volumes.size() || !Mapped(a[1], 4)) return kInvalid;
    std::lock_guard lock(driver_lock);
    W32(a[1], std::bit_cast<uint32_t>(volumes[a[0]]));
    return 0;
}

KERNEL_EXPORT(0x1F9, XAudioSetVoiceCategoryVolume) {
    if (a[0] >= volumes.size()) return kInvalid;
    std::lock_guard lock(driver_lock);
    volumes[a[0]] = float(a.Float(0));
    for (auto& client : clients)
        if (client) client->changed |= 1u << a[0];
    return 0;
}

// The two-argument layout follows Xenia Edge. The 5632 thunk at 82803E98
// passes a null second argument and has no known caller on this disc.
KERNEL_EXPORT(0x1FD, XAudioQueryDriverPerformance) {
    if (!Mapped(a[1], 32)) return kInvalid;
    std::lock_guard lock(driver_lock);
    Client* client = FindClient(a[0]);
    if (!client) return kInvalid;
    W32(a[1], client->submitted);
    W32(a[1] + 4, client->processed);
    W32(a[1] + 8, client->dropped);
    W32(a[1] + 12, client->pending ? 1000 * kSamples / kOutputRate : 0);
    for (uint32_t i = 16; i < 32; i += 4) W32(a[1] + i, 0);
    return 0;
}

}  // namespace audio
