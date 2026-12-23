#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "audio/xaudio2.h"

#ifdef _WIN32
#include <windows.h>
#include <wrl/client.h>
#include <xapo.h>
#include <xaudio2.h>
#include <xaudio2fx.h>
#else
#include <FAudio.h>
#include <FAudioFX.h>
#include <FAPO.h>
#include <chrono>
using DWORD = uint32_t;
using WORD = uint16_t;
using BYTE = uint8_t;
using HRESULT = int32_t;
using WAVEFORMATEX = FAudioWaveFormatEx;
using WAVEFORMATEXTENSIBLE = FAudioWaveFormatExtensible;
using XAUDIO2FX_REVERB_PARAMETERS = FAudioFXReverbParameters;
using XAUDIO2FX_REVERB_I3DL2_PARAMETERS = FAudioFXReverbI3DL2Parameters;
using XAUDIO2_VOICE_DETAILS = FAudioVoiceDetails;
using XAUDIO2_VOICE_STATE = FAudioVoiceState;
using XAUDIO2_BUFFER = FAudioBuffer;
constexpr HRESULT S_OK = 0, E_INVALIDARG = int32_t(0x80070057u);
constexpr auto WAVE_FORMAT_EXTENSIBLE = FAUDIO_FORMAT_EXTENSIBLE;
constexpr auto XAUDIO2_MAX_AUDIO_CHANNELS = FAUDIO_MAX_AUDIO_CHANNELS;
constexpr auto XAUDIO2_VOICE_NOSAMPLESPLAYED = FAUDIO_VOICE_NOSAMPLESPLAYED;
static bool SUCCEEDED(HRESULT hr) { return hr >= 0; }
static bool FAILED(HRESULT hr) { return hr < 0; }
static uint64_t GetTickCount64() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <iterator>
#include <mutex>
#include <utility>
#include <vector>

#include "core/log.h"

#ifdef _WIN32
using Microsoft::WRL::ComPtr;
#endif

namespace audio {

namespace {

constexpr uint32_t kRing = 16;
constexpr uint32_t kMaxFrames = 1024;

using Slot = std::array<float, kMaxFrames * kChannels>;

struct Device :
#ifdef _WIN32
    IXAudio2EngineCallback {
    ComPtr<IXAudio2> x2;
    IXAudio2MasteringVoice* master = nullptr;
    IXAudio2SourceVoice* voice = nullptr;
#else
    FAudioEngineCallback {
    FAudio* x2 = nullptr;
    FAudioMasteringVoice* master = nullptr;
    FAudioSourceVoice* voice = nullptr;
    Device() {
        OnProcessingPassStart = [](FAudioEngineCallback*) {};
        OnProcessingPassEnd = [](FAudioEngineCallback*) {};
        OnCriticalError = [](FAudioEngineCallback* cb, uint32_t error) {
            static_cast<Device*>(cb)->critical.store(int32_t(error));
        };
    }
#endif
    std::vector<Slot> ring = std::vector<Slot>(kRing);
    uint32_t next = 0;
    uint64_t check_layout_after = 0;
    bool callbacks = false;
    std::atomic<HRESULT> critical{S_OK};
#ifdef _WIN32
    void STDMETHODCALLTYPE OnProcessingPassStart() noexcept override {}
    void STDMETHODCALLTYPE OnProcessingPassEnd() noexcept override {}
    void STDMETHODCALLTYPE OnCriticalError(HRESULT error) noexcept override { critical.store(error); }
#endif
    ~Device() {
#ifdef _WIN32
        if (x2 && callbacks) x2->UnregisterForCallbacks(this);
        if (voice) voice->DestroyVoice();
        if (master) master->DestroyVoice();
#else
        if (x2 && callbacks) FAudio_UnregisterForCallbacks(x2, this);
        if (voice) FAudioVoice_DestroyVoice(voice);
        if (master) FAudioVoice_DestroyVoice(master);
        if (x2) FAudio_Release(x2);
#endif
    }
};

std::mutex g_lock;
Device* g_device = nullptr;
float g_master_volume = 1.0f;
std::atomic<uint32_t> g_mode{kOutputAuto};
std::atomic<bool> g_mode_changed{false};
OutputStatus g_status;
bool g_started = false, g_paused = false;
uint64_t g_retry_after = 0;

// the console's stereo downmix: centre and back pair at -3 dB, no sub
constexpr float kCentreFold = 0.7071f;
constexpr float kBackFold = 0.7071f;
constexpr DWORD kFront = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER | SPEAKER_LOW_FREQUENCY;
constexpr DWORD kBack = SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT;
constexpr DWORD kSide = SPEAKER_SIDE_LEFT | SPEAKER_SIDE_RIGHT;
constexpr float kSurroundSplit = 0.7071067811865475f;
// the speaker of each master channel, in its order
constexpr DWORD kSourceSpeaker[kChannels] = {SPEAKER_FRONT_LEFT, SPEAKER_FRONT_RIGHT, SPEAKER_FRONT_CENTER,
                                             SPEAKER_LOW_FREQUENCY, SPEAKER_BACK_LEFT, SPEAKER_BACK_RIGHT};

WAVEFORMATEXTENSIBLE FloatFormat(uint32_t channels) {
    static const DWORD kMasks[] = {0, SPEAKER_FRONT_CENTER, SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT, 0, 0, 0,
                                   SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT | SPEAKER_FRONT_CENTER |
                                       SPEAKER_LOW_FREQUENCY | SPEAKER_BACK_LEFT | SPEAKER_BACK_RIGHT};
    WAVEFORMATEXTENSIBLE f{};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = WORD(channels);
    f.Format.nSamplesPerSec = kOutputRate;
    f.Format.wBitsPerSample = 32;
    f.Format.nBlockAlign = WORD(channels * 4);
    f.Format.nAvgBytesPerSec = kOutputRate * channels * 4;
    f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = channels < std::size(kMasks) ? kMasks[channels] : 0;
    f.SubFormat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};  // IEEE float
    return f;
}

class HostReverb final : public Reverb {
public:
#ifdef _WIN32
    ComPtr<IXAPO> apo;
    ComPtr<IXAPOParameters> params;
#else
    FAPO* apo = nullptr;
    ~HostReverb() override {
        if (apo) { if (in) apo->UnlockForProcess(apo); apo->Release(apo); }
    }
#endif
    uint32_t in = 0;
    uint32_t out = 0;

    uint32_t InChannels() const override { return in; }
    uint32_t OutChannels() const override { return out; }

    void Set(const I3dl2& p) override {
        XAUDIO2FX_REVERB_I3DL2_PARAMETERS i{100,
                                            p.room,
                                            p.room_hf,
                                            p.rolloff,
                                            p.decay,
                                            p.decay_hf,
                                            p.reflections,
                                            p.reflections_delay,
                                            p.reverb,
                                            p.reverb_delay,
                                            p.diffusion,
                                            p.density,
                                            p.hf_reference};
        XAUDIO2FX_REVERB_PARAMETERS native{};
        ReverbConvertI3DL2ToNative(&i, &native);
        Parameters(native);
    }

    void Set(const NativeReverb& p) override {
        XAUDIO2FX_REVERB_PARAMETERS native{};
        native.WetDryMix = 100.f;
        native.ReflectionsDelay = p.reflections_delay;
        native.ReverbDelay = p.reverb_delay;
        native.RearDelay = p.rear_delay;
        native.PositionLeft = p.position_left;
        native.PositionRight = p.position_right;
        native.PositionMatrixLeft = p.position_matrix_left;
        native.PositionMatrixRight = p.position_matrix_right;
        native.EarlyDiffusion = p.early_diffusion;
        native.LateDiffusion = p.late_diffusion;
        native.LowEQGain = p.low_eq_gain;
        native.LowEQCutoff = p.low_eq_cutoff;
        native.HighEQGain = p.high_eq_gain;
        native.HighEQCutoff = p.high_eq_cutoff;
        native.RoomFilterFreq = p.room_filter_freq;
        native.RoomFilterMain = p.room_filter_main;
        native.RoomFilterHF = p.room_filter_hf;
        native.ReflectionsGain = p.reflections_gain;
        native.ReverbGain = p.reverb_gain;
        native.DecayTime = p.decay;
        native.Density = p.density;
        native.RoomSize = p.room_size;
        Parameters(native);
    }

    void Parameters(const XAUDIO2FX_REVERB_PARAMETERS& native) {
#ifdef _WIN32
        params->SetParameters(&native, sizeof native);
#else
        apo->SetParameters(apo, &native, sizeof native);
#endif
    }

    void Process(const float* src, float* dst, uint32_t frames) override {
#ifdef _WIN32
        XAPO_PROCESS_BUFFER_PARAMETERS pin{const_cast<float*>(src), XAPO_BUFFER_VALID, frames};
        XAPO_PROCESS_BUFFER_PARAMETERS pout{dst, XAPO_BUFFER_VALID, frames};
        apo->Process(1, &pin, 1, &pout, TRUE);
#else
        FAPOProcessBufferParameters pin{const_cast<float*>(src), FAPO_BUFFER_VALID, frames};
        FAPOProcessBufferParameters pout{dst, FAPO_BUFFER_VALID, frames};
        apo->Process(apo, 1, &pin, 1, &pout, 1);
#endif
    }
};

// the master's speakers have a centre, a sub and a back or side pair
bool HasSurround(DWORD mask) {
    bool back = (mask & kBack) == kBack;
    bool side = (mask & kSide) == kSide;
    return (mask & kFront) == kFront && (back || side);
}

// output index of a speaker in a channel mask, outputs follow the mask's bit order
int OutputOf(DWORD mask, DWORD speaker) {
    if (!(mask & speaker)) return -1;
    DWORD below = mask & (speaker - 1);
    int index = 0;
    for (; below; below &= below - 1) index++;
    return index;
}

// Source-major within each destination, as required by IXAudio2Voice::SetOutputMatrix.
// 7.1 expands each 5.1 surround into the matching back/side pair at -3 dB each.
std::vector<float> SurroundMatrix(DWORD mask, uint32_t outputs, bool expand = false) {
    std::vector<float> m(outputs * kChannels, 0.0f);
    bool no_back = (mask & kBack) != kBack;
    for (uint32_t s = 0; s < kChannels; s++) {
        DWORD speaker = kSourceSpeaker[s];
        if (no_back && speaker == SPEAKER_BACK_LEFT) speaker = SPEAKER_SIDE_LEFT;
        if (no_back && speaker == SPEAKER_BACK_RIGHT) speaker = SPEAKER_SIDE_RIGHT;
        int o = OutputOf(mask, speaker);
        if (o >= 0 && uint32_t(o) < outputs) m[o * kChannels + s] = expand && s >= 4 ? kSurroundSplit : 1.0f;
        if (expand && s >= 4) {
            o = OutputOf(mask, s == 4 ? SPEAKER_SIDE_LEFT : SPEAKER_SIDE_RIGHT);
            if (o >= 0 && uint32_t(o) < outputs) m[o * kChannels + s] = kSurroundSplit;
        }
    }
    return m;
}

// L = FL + kCentreFold C + kBackFold BL and R = FR + kCentreFold C + kBackFold BR without the sub, on the first two
// outputs. Mono, or a mono device, hears the average of the two, as the console's mono downmix.
std::vector<float> FoldToStereo(uint32_t outputs, bool mono, DWORD mask = 0) {
    static const float kLeft[kChannels] = {1, 0, kCentreFold, 0, kBackFold, 0};
    static const float kRight[kChannels] = {0, 1, kCentreFold, 0, 0, kBackFold};
    std::vector<float> m(outputs * kChannels, 0.0f);
    if (!outputs) return m;
    int left_out = mask ? OutputOf(mask, SPEAKER_FRONT_LEFT) : 0;
    int right_out = mask ? OutputOf(mask, SPEAKER_FRONT_RIGHT) : (outputs > 1 ? 1 : -1);
    if (left_out < 0 || right_out < 0) {
        int centre = OutputOf(mask, SPEAKER_FRONT_CENTER);
        if (centre < 0) {
            DWORD audible = mask & ~SPEAKER_LOW_FREQUENCY;
            centre = audible ? OutputOf(mask, audible & (~audible + 1)) : (mask ? -1 : 0);
        }
        left_out = centre; right_out = -1;
    }
    bool average = mono || right_out < 0;
    for (uint32_t s = 0; s < kChannels; s++) {
        float left = kLeft[s];
        float right = kRight[s];
        if (average) {
            left = (kLeft[s] + kRight[s]) * 0.5f;
            right = left;
        }
        if (left_out >= 0 && uint32_t(left_out) < outputs) m[size_t(left_out) * kChannels + s] = left;
        if (right_out >= 0 && uint32_t(right_out) < outputs) m[size_t(right_out) * kChannels + s] = right;
    }
    return m;
}

struct Routing {
    uint32_t active = kOutputStereo;
    bool expanded = false, fallback = false;
    std::vector<float> matrix;
};
Routing OutputRouting(uint32_t mode, DWORD mask, uint32_t outputs) {
    Routing result;
    if (!outputs || outputs > XAUDIO2_MAX_AUDIO_CHANNELS) return result;
    // Never infer surround speaker positions from channel count alone.
    if (std::popcount(mask) != outputs) mask = outputs == 1 ? SPEAKER_FRONT_CENTER :
        outputs == 2 ? SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT : 0;
    const bool surround = outputs >= 6 && HasSurround(mask);
    const bool surround71 = outputs >= 8 && (mask & (kFront | kBack | kSide)) == (kFront | kBack | kSide);
    if (mode == kOutputMono || outputs == 1) result.active = kOutputMono;
    else if ((mode == kOutputAuto || mode == kOutputSurround71) && surround71) result.active = kOutputSurround71;
    else if ((mode == kOutputAuto || mode == kOutputSurround || mode == kOutputSurround71) && surround) result.active = kOutputSurround;
    result.expanded = result.active == kOutputSurround71;
    result.fallback = mode != kOutputAuto && result.active != mode;
    result.matrix = result.active == kOutputSurround || result.expanded
        ? SurroundMatrix(mask, outputs, result.expanded) : FoldToStereo(outputs, result.active == kOutputMono, mask);
    return result;
}
const char* OutputName(uint32_t mode) {
    switch (mode) {
    case kOutputAuto: return "Auto";
    case kOutputStereo: return "stereo";
    case kOutputSurround: return "5.1";
    case kOutputMono: return "mono";
    case kOutputSurround71: return "7.1 (5.1 source expansion)";
    default: return "unknown";
    }
}
bool ApplyMatrix(Device& d) {
    XAUDIO2_VOICE_DETAILS details{};
#ifdef _WIN32
    d.master->GetVoiceDetails(&details);
#else
    FAudioVoice_GetVoiceDetails(d.master, &details);
#endif
    uint32_t outputs = details.InputChannels;
    DWORD mask = 0;
#ifdef _WIN32
    HRESULT hr = d.master->GetChannelMask(&mask);
#else
    HRESULT hr = FAudioMasteringVoice_GetChannelMask(d.master, &mask);
#endif
    const uint32_t mode = g_mode.load();
    Routing routing = OutputRouting(mode, mask, outputs);
    if (SUCCEEDED(hr)) hr = routing.matrix.empty() ? E_INVALIDARG :
#ifdef _WIN32
        d.voice->SetOutputMatrix(d.master, kChannels, outputs, routing.matrix.data());
#else
        FAudioVoice_SetOutputMatrix(d.voice, d.master, kChannels, outputs, routing.matrix.data(), FAUDIO_COMMIT_NOW);
#endif
    if (FAILED(hr)) {
        g_status.error = int32_t(hr);
        LOGE("audio: output matrix for %s failed %08X; previous routing retained", OutputName(mode), uint32_t(hr));
        return false;
    }
    g_status = {mode, routing.active, outputs, mask, true, routing.expanded, routing.fallback, false, 0};
    LOGR("audio: requested=%s active=%s endpoint_channels=%u mask=%08X%s", OutputName(mode),
         OutputName(routing.active), outputs, uint32_t(mask), routing.fallback ? " (device fallback)" : "");
    return true;
}

// the next ring slot, the audio output setting applied first
float* NextSlot(Device& d) {
    bool changed = g_mode_changed.exchange(false);
    if (uint64_t now = GetTickCount64(); now >= d.check_layout_after) {
        d.check_layout_after = now + 1000;
        XAUDIO2_VOICE_DETAILS details{};
        DWORD mask = 0;
#ifdef _WIN32
        d.master->GetVoiceDetails(&details);
        if (SUCCEEDED(d.master->GetChannelMask(&mask)))
#else
        FAudioVoice_GetVoiceDetails(d.master, &details);
        if (SUCCEEDED(FAudioMasteringVoice_GetChannelMask(d.master, &mask)))
#endif
            changed = changed || details.InputChannels != g_status.device_channels || mask != g_status.device_mask;
    }
    if (changed) ApplyMatrix(d);
    float* slot = d.ring[d.next].data();
    d.next = (d.next + 1) % kRing;
    return slot;
}

void Queue(Device& d, const float* slot, uint32_t frames) {
    XAUDIO2_BUFFER b{};
    b.AudioBytes = frames * kChannels * sizeof(float);
    b.pAudioData = reinterpret_cast<const BYTE*>(slot);
#ifdef _WIN32
    HRESULT hr = d.voice->SubmitSourceBuffer(&b);
#else
    HRESULT hr = FAudioSourceVoice_SubmitSourceBuffer(d.voice, &b, nullptr);
#endif
    if (FAILED(hr)) {
        g_status.error = int32_t(hr);
        g_status.ready = false;
        d.critical.store(hr);
        LOGE("audio: buffer submission failed %08X", uint32_t(hr));
    }
}

bool CreateOutput() {
    auto d = std::make_unique<Device>();
    WAVEFORMATEXTENSIBLE f = FloatFormat(kChannels);
#ifdef _WIN32
    HRESULT hr = XAudio2Create(&d->x2, 0, XAUDIO2_DEFAULT_PROCESSOR);
    if (SUCCEEDED(hr)) { hr = d->x2->RegisterForCallbacks(d.get()); d->callbacks = SUCCEEDED(hr); }
    // Default format and virtual endpoint allow XAudio2 to migrate devices without changing system settings.
    if (SUCCEEDED(hr)) hr = d->x2->CreateMasteringVoice(&d->master);
    if (SUCCEEDED(hr)) hr = d->x2->CreateSourceVoice(&d->voice, &f.Format);
#else
    HRESULT hr = FAudioCreate(&d->x2, 0, FAUDIO_DEFAULT_PROCESSOR);
    if (SUCCEEDED(hr)) { hr = FAudio_RegisterForCallbacks(d->x2, d.get()); d->callbacks = SUCCEEDED(hr); }
    if (SUCCEEDED(hr)) hr = FAudio_CreateMasteringVoice(d->x2, &d->master, 0, 0, 0, 0, nullptr);
    if (SUCCEEDED(hr)) hr = FAudio_CreateSourceVoice(d->x2, &d->voice, &f.Format, 0,
        FAUDIO_DEFAULT_FREQ_RATIO, nullptr, nullptr, nullptr);
#endif
    if (SUCCEEDED(hr)) hr = FAudioVoice_SetVolume(d->voice, g_master_volume, FAUDIO_COMMIT_NOW);
    if (SUCCEEDED(hr) && !ApplyMatrix(*d)) hr = HRESULT(g_status.error);
    if (SUCCEEDED(hr) && !g_paused) {
#ifdef _WIN32
        hr = d->voice->Start();
#else
        hr = FAudioSourceVoice_Start(d->voice, 0, FAUDIO_COMMIT_NOW);
#endif
    }
    if (FAILED(hr)) {
        g_status.ready = false; g_status.error = int32_t(hr);
        g_retry_after = GetTickCount64() + 1000;
        LOGE("audio: host output unavailable %08X; will retry", uint32_t(hr));
        return false;
    }
    g_mode_changed = false;
    g_retry_after = 0;
    g_device = d.release();
    return true;
}
bool EnsureOutput() {
    if (g_device) {
        HRESULT hr = g_device->critical.load();
        if (SUCCEEDED(hr)) return true;
        LOGE("audio: recreating failed host output %08X", uint32_t(hr));
        g_status.ready = false; g_status.error = int32_t(hr);
        delete g_device; g_device = nullptr;
    }
    return g_started && GetTickCount64() >= g_retry_after && CreateOutput();
}

}  // namespace

bool OpenOutput() {
    std::lock_guard lock(g_lock);
    g_started = true;
    return EnsureOutput();
}

uint32_t QueuedBuffers() {
    std::lock_guard lock(g_lock);
    if (!EnsureOutput()) return 0;
    XAUDIO2_VOICE_STATE st{};
#ifdef _WIN32
    g_device->voice->GetState(&st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
#else
    FAudioSourceVoice_GetState(g_device->voice, &st, XAUDIO2_VOICE_NOSAMPLESPLAYED);
#endif
    return st.BuffersQueued;
}

void Submit(const float* samples, uint32_t frames) {
    std::lock_guard lock(g_lock);
    if (!EnsureOutput() || frames > kMaxFrames) return;
    float* slot = NextSlot(*g_device);
    std::memcpy(slot, samples, frames * kChannels * sizeof(float));
    Queue(*g_device, slot, frames);
}

void SubmitStereo(const float* samples, uint32_t frames) {
    std::lock_guard lock(g_lock);
    if (!EnsureOutput() || frames > kMaxFrames) return;
    float* slot = NextSlot(*g_device);
    std::fill(slot, slot + frames * kChannels, 0.0f);
    for (uint32_t i = 0; i < frames; i++) {
        slot[i * kChannels] = samples[i * 2];
        slot[i * kChannels + 1] = samples[i * 2 + 1];
    }
    Queue(*g_device, slot, frames);
}

void SetMasterVolume(uint32_t percent) {
    std::lock_guard lock(g_lock);
    g_master_volume = std::min(percent, 100u) / 100.f;
    if (g_device) FAudioVoice_SetVolume(g_device->voice, g_master_volume, FAUDIO_COMMIT_NOW);
}

void SetOutputMode(uint32_t mode) {
    std::lock_guard lock(g_lock);
    if (mode > kOutputMax) mode = kOutputAuto;
    if (g_mode.exchange(mode) != mode) g_mode_changed = true;
}
OutputStatus GetOutputStatus() {
    std::lock_guard lock(g_lock);
    OutputStatus result = g_status;
    result.requested_mode = g_mode.load();
    result.pending = g_mode_changed.load();
    return result;
}

void SetPaused(bool paused) {
    std::lock_guard lock(g_lock);
    g_paused = paused;
    if (!EnsureOutput()) return;
#ifdef _WIN32
    HRESULT hr = paused ? g_device->voice->Stop() : g_device->voice->Start();
#else
    HRESULT hr = paused ? FAudioSourceVoice_Stop(g_device->voice, 0, FAUDIO_COMMIT_NOW) :
        FAudioSourceVoice_Start(g_device->voice, 0, FAUDIO_COMMIT_NOW);
#endif
    if (FAILED(hr)) {
        g_status.ready = false; g_status.error = int32_t(hr);
        g_device->critical.store(hr);
        LOGE("audio: %s failed %08X", paused ? "pause" : "resume", uint32_t(hr));
    }
}

std::unique_ptr<Reverb> MakeReverb(uint32_t in_channels, uint32_t out_channels, uint32_t frames) {
    auto r = std::make_unique<HostReverb>();
#ifdef _WIN32
    ComPtr<IUnknown> unknown;
    if (FAILED(XAudio2CreateReverb(&unknown)) || FAILED(unknown.As(&r->apo)) || FAILED(unknown.As(&r->params))) {
#else
    if (FAILED(FAudioCreateReverb(&r->apo, 0))) {
#endif
        LOGE("audio: the host reverb could not be made");
        return nullptr;
    }
    // the shapes the host reverb takes, nearest the console's first
    const std::pair<uint32_t, uint32_t> shapes[] = {
        {in_channels, out_channels}, {1, out_channels}, {2, out_channels}, {1, 2}, {2, 2}};
    for (auto [in, out] : shapes) {
        WAVEFORMATEXTENSIBLE fin = FloatFormat(in);
        WAVEFORMATEXTENSIBLE fout = FloatFormat(out);
#ifdef _WIN32
        XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS pin{&fin.Format, frames};
        XAPO_LOCKFORPROCESS_BUFFER_PARAMETERS pout{&fout.Format, frames};
        if (FAILED(r->apo->LockForProcess(1, &pin, 1, &pout))) continue;
#else
        FAPOLockForProcessBufferParameters pin{&fin.Format, frames};
        FAPOLockForProcessBufferParameters pout{&fout.Format, frames};
        if (FAILED(r->apo->LockForProcess(r->apo, 1, &pin, 1, &pout))) continue;
#endif
        r->in = in;
        r->out = out;
        return r;
    }
    LOGE("audio: no host reverb shape for %u to %u channels", in_channels, out_channels);
    return nullptr;
}

}  // namespace audio
