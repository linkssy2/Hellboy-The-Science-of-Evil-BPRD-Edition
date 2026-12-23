// XAudio (the XDK's audio engine) entry points the title calls, implemented on a host mixer that plays through
// XAudio2. The library's own engine programs the audio hardware, so none of it runs: voices, packets, submixes and
// the reverb live here, a frame of 256 samples at 48 kHz at a time, as the console mixes. Effects a title registers
// are its own code and run as such.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <deque>
#include <memory>
#include <limits>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if (defined(__clang__) || defined(__GNUC__)) && (defined(__x86_64__) || defined(_M_X64))
#define XAUDIO_FMA_DISPATCH 1
#include <immintrin.h>
#ifdef _WIN32
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#endif

#include "audio/xaudio2.h"
#include "audio/render_driver.h"
#include "audio/xma_decoder.h"
#include "core/diag.h"
#include "core/log.h"
#include "cpu/dispatch.h"
#include "cpu/ppc_ops.h"
#include "kernel/memory.h"
#include "xdk/audio_channel_map.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

// a title with no XAudio named leaves the engine out
#ifdef SUB_XAudioInitialize

using namespace kernel;

namespace xaudio {

namespace {

constexpr uint32_t kRate = audio::kOutputRate;
constexpr uint32_t kFrame = 256;        // samples per channel the engine mixes at a time
constexpr uint32_t kMasterChannels = 6;  // front left, front right, centre, LFE, back left, back right
constexpr uint32_t kMaxChannels = 8;
constexpr uint32_t kHandleBytes = 0x100;
constexpr uint32_t kSourcePartAt = 0x80;  // the source methods' object, inside the voice's block
constexpr uint32_t kVtableBytes = 0x80;
constexpr uint32_t kOk = 0;
constexpr uint32_t kFail = 0x80004005;        // E_FAIL
constexpr uint32_t kInvalidArg = 0x80070057;  // E_INVALIDARG
constexpr uint32_t kQueueMin = 3;              // host buffers of a frame kept queued, grown on a starve
constexpr uint32_t kQueueMax = 10;
constexpr uint32_t kXmaPacketBytes = audio::XmaDecoder::kPacketBytes;
constexpr uint32_t kXmaPacketsPerFrame = 16;  // a working stream needs one or two
constexpr uint8_t kReverbEffect = 3;  // the id of the library's reverb in its effect table

// a title's effect: registered as 12 bytes {u8 id out, GetSize, Create}, its object's vtable has Release at 4 and
// Process(this, buffer context, 0) at 0x18
constexpr uint32_t kRegisteredCreate = 0x08;
constexpr uint32_t kEffectRelease = 0x04;
constexpr uint32_t kEffectInfo = 0x08;
constexpr uint32_t kEffectGetParam = 0x0C;
constexpr uint32_t kEffectSetParam = 0x10;
constexpr uint32_t kEffectProcess = 0x18;
// the library's effect buffer: effects get the address 8 bytes in, samples are planar floats, 256 per channel
constexpr uint32_t kBufferContext = 0x08;
constexpr uint32_t kBufferRefs = 0x04;
constexpr uint32_t kBufferFormatChannels = 0x0D;
constexpr uint32_t kBufferFormatRate = 0x10;
constexpr uint32_t kBufferChannels = 0x15;
constexpr uint32_t kBufferRate = 0x18;
constexpr uint32_t kBufferSamples = 0x1C;
constexpr uint32_t kBufferHeader = 0x80;  // the samples follow, 128 byte aligned

// source voice init: type, then PCM channels and rate, or the XMA streams of 8 bytes {rate, u8 channels}
constexpr uint32_t kSourceType = 0x00;
constexpr uint32_t kPcmChannels = 0x04;
constexpr uint32_t kPcmRate = 0x08;
constexpr uint32_t kXmaStreams = 0x04;
constexpr uint32_t kXmaStream = 0x08;
constexpr uint32_t kXmaStreamBytes = 8;
constexpr uint32_t kXmaStreamChannels = 0x04;
constexpr uint32_t kSourceEffects = 0x44;
// packet done callback fn({context, packet context, status}) and its context
XDK_VALUE kSourceDoneCallback = XDK_XAudio_SourceDoneCallback;
XDK_VALUE kSourceDoneContext = XDK_XAudio_SourceDoneContext;
constexpr uint32_t kDoneInfoBytes = 12;
constexpr uint32_t kAborted = 0x80004004;  // E_ABORT, a flushed packet's status
// 16 bit PCM is 1 in every build, the other numbers move between builds
constexpr uint32_t kTypePcm = 1;
XDK_VALUE kTypePcm8 = XDK_XAudio_SourcePcm8;
XDK_VALUE kTypeFloat = XDK_XAudio_SourceFloat;
XDK_VALUE kTypeXma = XDK_XAudio_SourceXma;
// submix voice init: its input format {u8 type, u8 channels, u32 rate}, then the channels its effects put out
constexpr uint32_t kSubmixChannels = 0x01;
constexpr uint32_t kSubmixRate = 0x04;
constexpr uint32_t kSubmixEffectChannels = 0x09;  // 6 when zero
constexpr uint32_t kSubmixEffects = 0x0C;
constexpr uint32_t kSubmixOutput = 0x10;
// packet: buffer, bytes, loop count, loop start and length in bytes (0 to the end)
constexpr uint32_t kPacketBuffer = 0x00;
constexpr uint32_t kPacketBytes = 0x04;
constexpr uint32_t kPacketLoops = 0x08;
constexpr uint32_t kPacketLoopStart = 0x0C;
constexpr uint32_t kPacketLoopLength = 0x10;
XDK_VALUE kPacketContext = XDK_XAudio_PacketContext;
// the source part's 8 word packet: loop start and end in frames
constexpr uint32_t kBufferLoopEnd = 0x10;
constexpr uint32_t kBufferPacketContext = 0x1C;
constexpr uint32_t kLoopForever = 0xFFFFFFFF;
constexpr uint32_t kMaxLoops = 0xFF;
// GetVoiceState: started, and running with packets
constexpr uint8_t kStatePlaying = 0x01;
constexpr uint8_t kStateStarted = 0x40;
constexpr uint32_t kStartDeferred = 0x1;  // Start waits for XAudioStartDeferredVoices
constexpr uint32_t kSubmitLast = 0x1;     // Submit: no packets follow this one

struct Voice;

struct Output {
    Voice* dest = nullptr;  // null: the master
    std::vector<MapEntry> map;
};

struct Packet {
    uint32_t buffer = 0;
    uint32_t bytes = 0;
    uint32_t loops = 0;
    uint32_t loop_start = 0;  // frames
    uint32_t loop_end = 0;
    uint32_t context = 0;
};

// the library's reverb, run as the host's
struct Reverb {
    std::unique_ptr<audio::Reverb> host;
    uint32_t index = 0;  // in the voice's effect chain
    bool enabled = true;
    std::vector<float> in;
    std::vector<float> out;
    uint32_t trace_param = ~0u;
    uint32_t trace_caller = 0;
    uint32_t trace_values[12]{};
    bool trace_failed = false;
};

// a title's own effect, made by its Create and run by its Process on the mixer thread
struct GuestEffect {
    uint32_t object = 0;  // zero once released
    uint32_t buffer = 0;
    uint32_t output = 0;  // effects without the in-place flag need a separate output context
    uint32_t index = 0;
    uint8_t id = 0;
    uint16_t tail = 0;
    std::atomic<bool> enabled = true;
    bool trace_failed = false;
    uint32_t trace_calls = 0;
    uint32_t trace_param = ~0u, trace_type = ~0u, trace_bytes = 0, trace_caller = 0;
    uint32_t trace_words[16]{};
    ~GuestEffect() {
        if (buffer) mem::FreeSystem(buffer);
        if (output) mem::FreeSystem(output);
    }
};

struct Voice {
    uint32_t handle = 0;
    uint32_t refs = 1;
    uint32_t active_refs = 0;  // native +28: active senders, separate from object references
    bool active = false;
    bool tail_pending = false;
    uint16_t tail = 0;
    uint16_t tail_left = 0;
    bool source = false;
    uint8_t type = 0;
    uint32_t channels = 1;
    uint32_t rate = kRate;
    // The graph's float format is independent of the source packet's encoding/rate.
    uint8_t format_type = 0;
    uint32_t format_channels = 0;  // zero until explicitly set; older mappings retain their format behavior
    uint32_t format_rate = kRate;
    float volume = 1;
    float pitch = 0;  // octaves
    uint8_t trace_invalid_stages = 0;
    bool trace_invalid_route = false;
    std::vector<Output> outputs;
    std::vector<float> mix;  // a submix's input this frame
    uint32_t effect_channels = kMasterChannels;
    std::unique_ptr<Reverb> reverb;
    std::vector<std::shared_ptr<GuestEffect>> effects;
    // source
    std::deque<Packet> packets;
    double frame = 0;   // in the current packet, or in the XMA samples decoded
    uint32_t input_cursor = 0;  // consumed input, separate from resampler residual until a pending chunk runs
    std::array<float, kMaxChannels> boundary_sample{};
    int32_t boundary_end = -1;  // first frame after cached history; may be a nonzero loop start
    double played = 0;  // source frames since the voice was made
    bool started = false;
    uint8_t source_state = 0;  // underlying source: active 1, restart 2, fading 4, underrun 0x10
    uint16_t source_fade_left = 0;
    float source_gain = 1;    // native resampler current +24
    float source_target = 1;  // native resampler target +28, including Stop(0)'s fade
    bool pending = false;  // a deferred Start
    bool ending = false;   // Discontinuity: stops once its packets are played
    uint32_t done_callback = 0;
    uint32_t done_context = 0;
    std::unique_ptr<audio::XmaDecoder> xma;
    std::vector<float> pcm;  // XMA decoded, interleaved; retain headroom before voice gain
    uint32_t xma_packet = 0;   // next XMA packet in the current buffer
    uint32_t xma_budget = 0;   // XMA packets it may still decode this frame
};

struct Callback {
    uint32_t fn;
    uint32_t context;
};

struct Done {
    uint32_t fn;
    uint32_t context;
    uint32_t packet;
    uint32_t status;
};

std::recursive_mutex g_lock;
std::unordered_map<uint32_t, std::unique_ptr<Voice>> g_voices;  // by the handle the title holds
std::vector<Voice*> g_order;                                     // creation order, submixes mix in it
Voice* g_master = nullptr;                                       // made when a title first asks for it
std::unordered_map<uint32_t, Callback> g_callbacks;
std::vector<Done> g_done;  // packets the mixer finished, their callbacks run outside g_lock
uint32_t g_next_callback = 1;
uint32_t g_engine_refs = 0;
uint32_t g_next_effect = 0x80;
std::unordered_map<uint8_t, uint32_t> g_effect_create;  // registered id to its Create
std::mutex g_effect_lock;  // held while effect code runs, never together with g_lock
std::mutex g_allocator_lock;
std::unordered_set<uint32_t> g_effect_allocations;
std::once_flag g_started;
uint32_t g_trace_queued_stops = 0, g_trace_empty_stops = 0;  // protected by g_lock

// the voice itself, or its source methods' object
Voice* Find(uint32_t handle) {
    auto it = g_voices.find(handle);
    if (it == g_voices.end()) it = g_voices.find(handle - kSourcePartAt);
    return it != g_voices.end() ? it->second.get() : nullptr;
}

// Native common Start/Stop propagate activity only on transitions. A new Start
// during a tail cancels that tail without incrementing downstream references.
void Activate(Voice& v) {
    v.tail_pending = false;
    if (v.active) return;
    v.active = true;
    for (const Output& output : v.outputs) {
        if (!output.dest) continue;
        ++output.dest->active_refs;
        Activate(*output.dest);
    }
}

void Deactivate(Voice& v, bool immediate) {
    if (!v.active) return;
    if (!immediate) {
        v.tail_pending = true;
        v.tail_left = v.tail;
        return;
    }
    v.active = false;
    v.tail_pending = false;
    if (v.source) v.source_state &= ~0x57u;
    for (const Output& output : v.outputs)
        if (output.dest && --output.dest->active_refs == 0) Deactivate(*output.dest, false);
}

// Called once before a voice's processing pass, matching 82A5C9F0. A zero
// counter stops on this pass; a nonzero counter permits one more tail block.
bool ProcessActive(Voice& v) {
    if (!v.active) return false;
    if (v.tail_pending) {
        if (!v.tail_left) {
            Deactivate(v, true);
            return false;
        }
        --v.tail_left;
    }
    return true;
}

uint32_t Virtual(uint32_t address) {
    return address && address < mem::kPhysicalSize ? mem::VirtualFromPhysical(address) : address;
}

// Graph

std::vector<MapEntry> ReadMap(uint32_t map) {
    std::vector<MapEntry> v;
    if (!map) return v;
    uint32_t n = R8(map);
    uint32_t e = R32(map + 4);
    for (uint32_t i = 0; i < n && e; i++) v.push_back({R8(e + i * 8), R8(e + i * 8 + 1), GF(e + i * 8 + 4)});
    return v;
}

// {u8 count, entries of {voice, channel map}}
std::vector<Output> ReadOutputs(uint32_t output, uint32_t channels) {
    std::vector<Output> v;
    if (!output) return v;
    uint32_t n = R8(output);
    uint32_t e = R32(output + 4);
    for (uint32_t i = 0; i < n && e; i++) {
        uint32_t dest = R32(e + i * 8);
        Voice* to = dest ? Find(dest) : nullptr;
        if (dest && !to) continue;
        const uint32_t map = R32(e + i * 8 + 4);
        const uint32_t dest_channels = to && to != g_master ? to->channels : kMasterChannels;
        v.push_back({to == g_master ? nullptr : to,
                     !map && XDK_XAudio_DefaultMap == 1 ? DefaultChannelMap(channels, dest_channels) : ReadMap(map)});
    }
    return v;
}

// the console's default: channel to channel, mono to both fronts
std::vector<Output> DefaultOutputs(uint32_t channels) {
    Output o;
    if (XDK_XAudio_DefaultMap == 1) {
        o.map = DefaultChannelMap(channels, kMasterChannels);
        return {o};
    }
    if (channels == 1) o.map = {{0, 0, 1.0f}, {0, 1, 1.0f}};
    for (uint32_t c = 0; channels > 1 && c < channels && c < kMasterChannels; c++)
        o.map.push_back({uint8_t(c), uint8_t(c), 1.0f});
    return {o};
}

std::unique_ptr<Reverb> MakeReverb(uint32_t in, uint32_t out) {
    auto r = std::make_unique<Reverb>();
    r->host = audio::MakeReverb(in, out, kFrame);
    if (!r->host) return nullptr;
    r->in.resize(size_t(kFrame) * r->host->InChannels());
    r->out.resize(size_t(kFrame) * r->host->OutChannels());
    return r;
}

void PF(uint32_t va, float f) {
    uint32_t v;
    std::memcpy(&v, &f, 4);
    W32(va, v);
}

// the allocator object Create takes: alloc(this, size) at 0x14, the other slots do nothing
void AllocatorAlloc(PPCContext& ctx, uint8_t*) {
    uint32_t address = mem::AllocSystem(uint32_t(ctx.r[4]), 128);
    if (address) {
        std::lock_guard lock(g_allocator_lock);
        g_effect_allocations.insert(address);
    }
    ctx.r[3] = address;
}
void FreeEffectAllocation(uint32_t address) {
    std::lock_guard lock(g_allocator_lock);
    if (g_effect_allocations.erase(address)) mem::FreeSystem(address);
}
void AllocatorNothing(PPCContext& ctx, uint8_t*) { ctx.r[3] = 0; }

uint32_t Allocator() {
    constexpr uint32_t kSlots = 8;
    constexpr uint32_t kAllocSlot = 0x14 / 4;
    static const uint32_t object = [] {
        uint32_t o = mem::AllocSystem(4 + kSlots * 4);
        W32(o, o + 4);
        for (uint32_t i = 0; i < kSlots; i++)
            W32(o + 4 + i * 4, dispatch::HostThunk(i == kAllocSlot ? AllocatorAlloc : AllocatorNothing));
        return o;
    }();
    return object;
}

uint32_t NewEffectBuffer(uint32_t channels) {
    uint32_t b = mem::AllocSystem(kBufferHeader + kMaxChannels * kFrame * 4, 128);
    if (!b) return 0;
    std::memset(HostPtr(b), 0, kBufferHeader);
    W32(b + kBufferRefs, 1);
    W8(b + kBufferFormatChannels, uint8_t(kMaxChannels));
    W32(b + kBufferFormatRate, kRate);
    W8(b + kBufferChannels, uint8_t(channels));
    W32(b + kBufferRate, kRate);
    W32(b + kBufferSamples, b + kBufferHeader);
    return b;
}

void ReleaseEffect(PPCContext& ctx, GuestEffect& e);
bool TraceAudio();

std::shared_ptr<GuestEffect> MakeGuestEffect(PPCContext& ctx, uint32_t create, uint32_t init, uint32_t channels) {
    uint32_t out = mem::AllocSystem(4);
    if (!out) return nullptr;
    W32(out, 0);
    uint32_t hr = uint32_t(CallGuest(ctx, create, {init, Allocator(), out}));
    uint32_t object = R32(out);
    mem::FreeSystem(out);
    if (hr || !object) {
        FreeEffectAllocation(object);
        LOGR("xaudio: effect %u failed to create (%08X), the voice plays dry", R8(init), hr);
        return nullptr;
    }
    auto e = std::make_shared<GuestEffect>();
    e->object = object;
    e->id = R8(init);
    uint32_t info = mem::AllocSystem(4);
    if (!info) {
        LOGR("xaudio: effect %u GetInfo output allocation failed", R8(init));
        ReleaseEffect(ctx, *e);
        return nullptr;
    }
    W32(info, 0);
    uint32_t get_info = R32(R32(object) + kEffectInfo);
    hr = uint32_t(CallGuest(ctx, get_info, {object, info}));
    uint32_t flags = R8(info);
    e->tail = R16(info + 2);
    mem::FreeSystem(info);
    if (hr) {
        LOGR("xaudio: effect %u object %08X GetInfo %08X failed (%08X)", R8(init), object, get_info, hr);
        ReleaseEffect(ctx, *e);
        return nullptr;
    }
    e->buffer = NewEffectBuffer(channels);
    if (!(flags & 1)) e->output = NewEffectBuffer(channels);
    if (!e->buffer || (!(flags & 1) && !e->output)) {
        LOGR("xaudio: effect %u audio buffer allocation failed", R8(init));
        ReleaseEffect(ctx, *e);
        return nullptr;
    }
    if (TraceAudio())
        LOGR("audio-trace: factory id=%u create=%08X object=%08X flags=%u tail=%u channels=%u",
             e->id, create, object, flags, e->tail, channels);
    return e;
}

uint32_t RegisteredCreate(uint8_t id) {
    std::lock_guard lock(g_lock);
    auto it = g_effect_create.find(id);
    return it != g_effect_create.end() ? it->second : 0;
}

// {u8 count, entries of pointers to {u8 effect id, init}}: the library's reverb runs as the host's, a title's own
// effect as its guest code; called without g_lock
void ReadEffects(PPCContext& ctx, Voice& v, uint32_t chain) {
    if (!chain) return;
    uint32_t n = R8(chain);
    uint32_t e = R32(chain + 4);
    for (uint32_t i = 0; i < n && e; i++) {
        uint32_t init = R32(e + i * 4);
        uint8_t id = R8(init);
        uint32_t create = RegisteredCreate(id);
        if (id == kReverbEffect && !v.reverb) {
            v.reverb = MakeReverb(v.channels, v.effect_channels);
            if (v.reverb) {
                v.reverb->index = i;
                if (XDK_XAudio_OutputRamp == 1) v.tail = std::max<uint16_t>(v.tail, 3750);
            }
        } else if (create) {
            if (auto effect = MakeGuestEffect(ctx, create, init, v.channels)) {
                effect->index = i;
                v.tail = std::max(v.tail, effect->tail);
                v.effects.push_back(std::move(effect));
            }
        } else {
            LOGR("xaudio: effect %u not run, the voice plays dry", id);
        }
    }
}

// Diagnostic sampling is opt-in and bounded; no audio samples or guest buffers are saved.
bool TraceAudio() {
    static const bool enabled = [] {
        const char* value = std::getenv("XEX_AUDIO_TRACE");
        return value && *value && std::strcmp(value, "0") != 0;
    }();
    return enabled;
}

struct Signal {
    float peak[kMaxChannels]{};
    uint32_t invalid = 0;
    float Max() const { return *std::max_element(peak, peak + kMaxChannels); }
};

Signal Measure(const std::vector<float>& samples, uint32_t channels) {
    Signal signal;
    if (!channels || channels > kMaxChannels) return signal;
    for (size_t i = 0; i < samples.size(); ++i) {
        const float sample = samples[i];
        if (std::isfinite(sample)) signal.peak[i % channels] = std::max(signal.peak[i % channels], std::abs(sample));
        else signal.invalid++;
    }
    return signal;
}

// With g_lock held: show whether a nonzero voice can reach any destination channel.
void TraceVoice(const Voice& v, const char* stage, const std::vector<float>& samples, uint32_t channels,
                bool routes = false) {
    uint32_t entries = 0, valid = 0;
    float gain = 0;
    for (const Output& output : v.outputs) {
        const uint32_t destination_channels = output.dest ? output.dest->channels : kMasterChannels;
        for (const MapEntry& entry : output.map) {
            entries++;
            if (entry.in < channels && entry.out < destination_channels) {
                valid++;
                gain = std::max(gain, std::abs(entry.volume));
            }
        }
    }
    const Signal signal = Measure(samples, channels);
    LOGR("audio-trace: %s voice=%08X type=%u channels=%u rate=%u gain=%.5g packets=%zu effects=%zu "
         "outputs=%zu maps=%u/%u mapGain=%.5g peak=%.5g nonfinite=%u",
         stage, v.handle, unsigned(v.type), channels, v.rate, v.volume, v.packets.size(), v.effects.size(),
         v.outputs.size(), valid, entries, gain, signal.Max(), signal.invalid);
    if (!routes) return;
    if (v.source) {
        const Packet* packet = v.packets.empty() ? nullptr : &v.packets.front();
        LOGR("audio-trace: queue voice=%08X started=%u deferred=%u frame=%.0f played=%.0f callback=%08X "
             "callbackContext=%08X packet=%08X bytes=%u packetContext=%08X loops=%u", v.handle,
             unsigned(v.started), unsigned(v.pending), v.frame, v.played, v.done_callback, v.done_context,
             packet ? packet->buffer : 0, packet ? packet->bytes : 0, packet ? packet->context : 0,
             packet ? packet->loops : 0);
    }
    for (size_t i = 0; i < std::min(v.outputs.size(), size_t(8)); ++i) {
        const Output& output = v.outputs[i];
        const uint32_t destination_channels = output.dest ? output.dest->channels : kMasterChannels;
        uint32_t valid_maps = 0;
        float map_gain = 0, contribution = 0;
        for (const MapEntry& entry : output.map) {
            if (entry.in >= channels || entry.out >= destination_channels) continue;
            valid_maps++;
            map_gain = std::max(map_gain, std::abs(entry.volume));
            contribution = std::max(contribution, signal.peak[entry.in] * std::abs(entry.volume));
        }
        LOGR("audio-trace: route voice=%08X output=%zu dest=%08X channels=%u maps=%u/%zu "
             "mapGain=%.5g maxContribution=%.5g", v.handle, i, output.dest ? output.dest->handle : 0,
             destination_channels, valid_maps, output.map.size(), map_gain, contribution);
    }
}

// Independent of sampled route budgets: the first invalid block must identify its producer.
void TraceInvalidVoice(Voice& v, const char* stage, uint8_t bit, const std::vector<float>& samples, uint32_t channels) {
    static uint32_t failures = 0;
    if (!TraceAudio() || failures >= 16 || (v.trace_invalid_stages & bit)) return;
    const Signal signal = Measure(samples, channels);
    if (!signal.invalid) return;
    v.trace_invalid_stages |= bit;
    failures++;
    LOGR("audio-trace: first-nonfinite stage=%s voice=%08X pitch=%.9g ratio=%.9g volume=%.9g xmaPacket=%u pcmSamples=%zu",
         stage, v.handle, v.pitch, std::exp2(v.pitch), v.volume, v.xma_packet, v.pcm.size());
    if (v.source && v.type == kTypeXma) {
        const Signal decoded = Measure(v.pcm, v.channels);
        LOGR("audio-trace: decoded-at-first-nonfinite voice=%08X peak=%.9g invalid=%u", v.handle, decoded.Max(), decoded.invalid);
    }
    TraceVoice(v, stage, samples, channels, true);
}

// a frame through the effect, in place; with g_effect_lock held
void RunEffect(PPCContext& ctx, GuestEffect& e, std::vector<float>& samples, uint32_t& channels, bool trace = false,
               uint32_t voice = 0) {
    static uint32_t failures = 0;
    const bool check_invalid = TraceAudio() && failures < 16 && !e.trace_failed;
    const Signal before = trace || check_invalid ? Measure(samples, channels) : Signal{};
    const uint32_t input_channels = channels;
    W8(e.buffer + kBufferChannels, uint8_t(channels));
    uint32_t planar = e.buffer + kBufferHeader;
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t s = 0; s < kFrame; s++) PF(planar + (c * kFrame + s) * 4, samples[s * channels + c]);
    uint32_t process = R32(R32(e.object) + kEffectProcess);
    // This title's five-output delay effect has a verified 0x68-byte object. Capture its pre-call state,
    // not only the already-updated gains after Process, and leave other registered effect ABIs alone.
    const bool spatial_state = check_invalid && process == 0x82261F10;
    uint32_t states[5]{}, targets[5]{}, currents[5]{}, gain_step = 0, inverse_frame = 0;
    if (spatial_state) {
        for (uint32_t i = 0; i < 5; i++) {
            states[i] = R32(e.object + 4 + i * 12);
            targets[i] = R32(e.object + 12 + i * 12);
            currents[i] = R32(e.object + 0x40 + i * 4);
        }
        gain_step = R32(0x82E4A4E8);
        inverse_frame = R32(0x820722C4);
    }
    if (e.output) {
        W8(e.output + kBufferChannels, uint8_t(channels));
        std::memcpy(HostPtr(e.output + kBufferHeader), HostPtr(planar), size_t(kFrame) * channels * 4);
    }
    uint32_t hr = uint32_t(CallGuest(ctx, process,
        {e.object, e.buffer + kBufferContext, e.output ? e.output + kBufferContext : 0}));
    if (TraceAudio() && e.trace_calls < 4096 && (e.trace_calls++ % 1024) == 0)
        LOGR("audio-trace: process id=%u fn=%08X object=%08X voice=%08X calls=%u frames=%u channels=%u hr=%08X",
             e.id, process, e.object, voice, e.trace_calls, e.trace_calls * kFrame, channels, hr);
    if (hr) {
        LOGR("xaudio: effect %u Process failed (%08X)", e.index, hr);
        return;
    }
    if (e.output) {
        uint32_t out_channels = R8(e.output + kBufferChannels);
        if (!out_channels || out_channels > kMaxChannels) {
            LOGR("xaudio: effect %u returned invalid channel count %u", e.index, out_channels);
            return;
        }
        channels = out_channels;
        planar = e.output + kBufferHeader;
        samples.resize(size_t(kFrame) * channels);
    }
    for (uint32_t c = 0; c < channels; c++)
        for (uint32_t s = 0; s < kFrame; s++) samples[s * channels + c] = GF(planar + (c * kFrame + s) * 4);
    if (trace || check_invalid) {
        const Signal after = Measure(samples, channels);
        const bool failed = check_invalid && after.invalid;
        if (failed) {
            e.trace_failed = true;
            failures++;
            LOGR("audio-trace: effect-first-nonfinite voice=%08X id=%u object=%08X param=%u type=%u bytes=%u caller=%08X words=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X",
                 voice, unsigned(e.id), e.object, e.trace_param, e.trace_type, e.trace_bytes, e.trace_caller,
                 e.trace_words[0], e.trace_words[1], e.trace_words[2], e.trace_words[3],
                 e.trace_words[4], e.trace_words[5], e.trace_words[6], e.trace_words[7],
                 e.trace_words[8], e.trace_words[9], e.trace_words[10], e.trace_words[11],
                 e.trace_words[12], e.trace_words[13], e.trace_words[14], e.trace_words[15]);
            if (spatial_state) {
                LOGR("audio-trace: spatial-effect-first-invalid voice=%08X object=%08X gainStep=%08X->%08X inverseFrame=%08X->%08X",
                     voice, e.object, gain_step, R32(0x82E4A4E8), inverse_frame, R32(0x820722C4));
                for (uint32_t i = 0; i < 5; i++)
                    LOGR("audio-trace: spatial-effect-channel voice=%08X channel=%u state=%08X->%08X target=%08X->%08X current=%08X->%08X",
                         voice, i, states[i], R32(e.object + 4 + i * 12), targets[i], R32(e.object + 12 + i * 12),
                         currents[i], R32(e.object + 0x40 + i * 4));
            }
        }
        if (trace || failed) LOGR("audio-trace: effect id=%u index=%u object=%08X process=%08X channels=%u->%u peak=%.9g->%.9g "
             "nonfinite=%u->%u separate=%u", unsigned(e.id), e.index, e.object, process, input_channels,
             channels, before.Max(), after.Max(), before.invalid, after.invalid, e.output != 0);
    }
}

void ReleaseEffect(PPCContext& ctx, GuestEffect& e) {
    std::lock_guard lock(g_effect_lock);
    // Some guest effects only decrement their reference count; free allocations we own once it reaches zero.
    if (!CallGuest(ctx, R32(R32(e.object) + kEffectRelease), {e.object})) FreeEffectAllocation(e.object);
    e.object = 0;
}

// 4802 param0 is packed native data; its density is a fraction and its room size is in meters.
void TraceReverb(const Reverb& r, uint32_t voice, const char* reason) {
    const auto* w = r.trace_values;
    LOGR("audio-trace: reverb-%s voice=%08X param=%u caller=%08X native=%u words=%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X,%08X",
         reason, voice, r.trace_param, r.trace_caller, XDK_XAudio_ReverbNative == 1 && r.trace_param == 0,
         w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11]);
    auto f = [&](size_t i) { float value; std::memcpy(&value, &w[i], sizeof value); return value; };
    if (XDK_XAudio_ReverbNative == 1 && r.trace_param == 0)
        LOGR("audio-trace: reverb-native voice=%08X delays=%u/%u/%u positions=%u/%u/%u/%u diffusion=%u/%u lowEQ=%u/%u highEQ=%u/%u roomHz=%.9g roomMain=%.9g roomHF=%.9g reflections=%.9g reverb=%.9g decay=%.9g density=%.9g roomMeters=%.9g",
             voice, w[0], w[1] >> 24, (w[1] >> 16) & 255, (w[1] >> 8) & 255, w[1] & 255,
             w[2] >> 24, (w[2] >> 16) & 255, (w[2] >> 8) & 255, w[2] & 255,
             w[3] >> 24, (w[3] >> 16) & 255, (w[3] >> 8) & 255, w[3] & 255,
             f(4), f(5), f(6), f(7), f(8), f(9), f(10), f(11));
}

void SetReverb(Reverb& r, uint32_t param, uint32_t p, uint32_t voice, uint32_t caller) {
    if (TraceAudio()) {
        r.trace_param = param;
        r.trace_caller = caller;
        for (uint32_t i = 0; i < 12; i++) r.trace_values[i] = R32(p + i * 4);
        static uint32_t changes = 0;
        if (changes++ < 64) TraceReverb(r, voice, "set");
    }
    if (XDK_XAudio_ReverbNative == 1 && param == 0) {
        r.host->Set(audio::NativeReverb{
            R32(p), R8(p + 4), R8(p + 5), R8(p + 6), R8(p + 7), R8(p + 8), R8(p + 9),
            R8(p + 10), R8(p + 11), R8(p + 12), R8(p + 13), R8(p + 14), R8(p + 15),
            GF(p + 16), GF(p + 20), GF(p + 24), GF(p + 28), GF(p + 32), GF(p + 36),
            GF(p + 40) * 100.0f, GF(p + 44) * 3.28083992f});
        return;
    }
    auto i32 = [](uint32_t va) { return int32_t(R32(va)); };
    r.host->Set(audio::I3dl2{i32(p), i32(p + 4), GF(p + 8), GF(p + 12), GF(p + 16), i32(p + 20),
                 GF(p + 24), i32(p + 28), GF(p + 32), GF(p + 36), GF(p + 40), GF(p + 44)});
}

// Sources

uint32_t BlockAlign(const Voice& v) {
    if (v.type == kTypePcm8) return v.channels;
    if (v.type == kTypeFloat) return v.channels * 4;
    return v.channels * 2;
}

void DropPackets(Voice& v, uint32_t status, std::vector<Done>& done) {
    if (v.done_callback)
        for (const Packet& p : v.packets) done.push_back({v.done_callback, v.done_context, p.context, status});
    v.packets.clear();
    v.boundary_end = -1;
    v.frame = 0;
    v.input_cursor = 0;
    v.xma_packet = 0;
    v.pcm.clear();
}

float SourceSample(Voice& v, uint32_t f, uint32_t c);

// the voice's current packet starts over, or the next one; false once the queue is empty
bool NextPacket(Voice& v, uint32_t end) {
    if (end)
        for (uint32_t c = 0; c < v.channels; ++c) v.boundary_sample[c] = SourceSample(v, end - 1, c);
    // Native resampling retains fractional and whole-frame overshoot across input chunks.
    v.frame -= end;
    Packet& p = v.packets.front();
    uint32_t start = 0;
    if (p.loops) {
        if (p.loops != kLoopForever) p.loops--;
        start = v.type == kTypeXma ? 0 : p.loop_start;
        v.frame += start;
    } else {
        if (v.done_callback) g_done.push_back({v.done_callback, v.done_context, p.context, kOk});
        v.packets.pop_front();
    }
    v.boundary_end = v.frame < start ? int32_t(start) : -1;
    v.input_cursor = start;
    v.xma_packet = 0;
    v.pcm.clear();
    return !v.packets.empty();
}

// a frame of the source at position f, channel c, from PCM in guest memory or decoded XMA
float SourceSample(Voice& v, uint32_t f, uint32_t c) {
    if (v.type == kTypeXma) return v.pcm[size_t(f) * v.channels + c];
    const Packet& p = v.packets.front();
    if (v.type == kTypePcm8) return (int(R8(p.buffer + f * BlockAlign(v) + c)) - 128) / 128.0f;
    if (v.type == kTypeFloat) return GF(p.buffer + f * BlockAlign(v) + c * 4);
    return int16_t(R16(p.buffer + f * BlockAlign(v) + c * 2)) / 32768.0f;
}

// decoded XMA up to frame f of the current buffer; false past its end
bool XmaReady(Voice& v, uint32_t f) {
    const Packet& p = v.packets.front();
    uint32_t packets = p.bytes / kXmaPacketBytes;
    while (v.pcm.size() / v.channels <= f) {
        if (v.xma_packet >= packets || !v.xma_budget) return false;
        v.xma_budget--;
        v.xma->Packet(static_cast<const uint8_t*>(HostPtr(p.buffer + v.xma_packet++ * kXmaPacketBytes)), v.pcm);
    }
    return true;
}

// the frames the current packet plays to
uint32_t PacketEnd(Voice& v) {
    const Packet& p = v.packets.front();
    if (v.type == kTypeXma) return ~0u;
    uint32_t end = p.bytes / BlockAlign(v);
    return p.loops && p.loop_end ? std::min(p.loop_end, end) : end;
}

bool FrameReady(Voice& v, uint32_t f) { return v.type == kTypeXma ? XmaReady(v, f) : f < PacketEnd(v); }

// decoding stops for the frame and picks up on the next, so the engine never waits on it
void ReportXmaStall(const Voice& v) {
    static bool logged = false;
    if (std::exchange(logged, true)) return;
    LOGR("xaudio: XMA voice at %u Hz, %u channels, pitch %.2f decodes %u packets a frame without enough samples", v.rate,
         v.channels, v.pitch, kXmaPacketsPerFrame);
}

// one output frame of the voice into out (channels interleaved), resampled by its rate and pitch
void RenderSource(Voice& v, float* out) {
    if (XDK_XAudio_OutputRamp == 1 && (v.source_state & 2)) {
        // Native restart discards phase/history, not the already consumed input cursor.
        v.frame = v.input_cursor;
        v.boundary_end = -1;
        v.boundary_sample.fill(0);
        v.source_gain = v.source_target = v.volume;
        v.source_state &= ~2u;
    }
    if (XDK_XAudio_OutputRamp == 1 && (v.source_state & 4) && v.source_fade_left)
        v.source_target = --v.source_fade_left ? v.source_target * .5f : 0;
    double step = double(v.rate) / kRate * std::exp2(v.pitch);
    constexpr uint32_t kMaxTurns = 64;  // packets or loops that play nothing
    uint32_t s = 0;
    uint32_t turns = 0;
    bool gain_chunk = true;
    float gain_step = 0;
    v.xma_budget = kXmaPacketsPerFrame;
    while (s < kFrame && !v.packets.empty()) {
        const size_t decoded_before = v.pcm.size();
        const bool history = v.boundary_end >= 0 && v.frame < v.boundary_end;
        uint32_t f = history ? uint32_t(v.boundary_end) : uint32_t(v.frame);
        if (!FrameReady(v, f)) {
            if (v.type == kTypeXma && !v.xma_budget && v.xma_packet < v.packets.front().bytes / kXmaPacketBytes) {
                v.input_cursor = uint32_t(v.pcm.size() / v.channels);
                ReportXmaStall(v);
                break;
            }
            if (++turns > kMaxTurns) {
                DropPackets(v, kOk, g_done);
                break;
            }
            NextPacket(v, v.type == kTypeXma ? uint32_t(v.pcm.size() / v.channels) : PacketEnd(v));
            gain_chunk = true;
            continue;
        }
        const bool next_ready = history || FrameReady(v, f + 1);
        if (!next_ready && v.type == kTypeXma && !v.xma_budget &&
            v.xma_packet < v.packets.front().bytes / kXmaPacketBytes) {
            v.input_cursor = uint32_t(v.pcm.size() / v.channels);
            ReportXmaStall(v);
            break;
        }
        if (!next_ready && (v.packets.front().loops || v.packets.size() > 1)) {
            if (++turns > kMaxTurns) {
                DropPackets(v, kOk, g_done);
                break;
            }
            // Keep the final input sample as history, then interpolate against the next chunk.
            NextPacket(v, v.type == kTypeXma ? uint32_t(v.pcm.size() / v.channels) : PacketEnd(v));
            gain_chunk = true;
            continue;
        }
        if (XDK_XAudio_OutputRamp == 1 && (gain_chunk || v.pcm.size() != decoded_before)) {
            // Native resampler recomputes the gain increment for each available input chunk.
            const float remaining = float(kFrame - s);
            const auto reciprocal = (PPCf32x4)ppc_vrefp((PPCVec)(PPCf32x4{remaining, remaining, remaining, remaining}));
            gain_step = (v.source_target - v.source_gain) * reciprocal[0];
            gain_chunk = false;
        }
        uint32_t g = history || !next_ready ? f : f + 1;
        double t = v.frame - f + (history ? 1 : 0);
        for (uint32_t c = 0; c < v.channels; c++) {
            float a = history ? v.boundary_sample[c] : SourceSample(v, f, c);
            out[s * v.channels + c] = float(a + (SourceSample(v, g, c) - a) * t) *
                                      (XDK_XAudio_OutputRamp == 1 ? v.source_gain : v.volume);
        }
        if (XDK_XAudio_OutputRamp == 1) v.source_gain += gain_step;
        // shortcut: exact output-cap/chunk-end alignment retains whole overshoot; native output-full path drops that integer part.
        v.frame += step;
        const uint32_t end = v.type == kTypeXma ? uint32_t(v.pcm.size() / v.channels) : PacketEnd(v);
        v.input_cursor = uint32_t(std::min(double(end), std::max(double(f), std::floor(v.frame))));
        if (v.boundary_end >= 0 && v.frame >= v.boundary_end) v.boundary_end = -1;
        v.played += step;
        s++;
        turns = 0;
    }
}

// Mixing

float* Destination(Voice* dest, std::vector<float>& master, uint32_t& channels) {
    if (!dest) {
        channels = kMasterChannels;
        return master.data();
    }
    channels = dest->channels;
    return dest->mix.data();
}

// in holds the voice's frame at in_channels; map entries past the destination's channels are dropped
void Route(Voice& v, const float* in, uint32_t in_channels, std::vector<float>& master) {
    static uint32_t failures = 0;
    bool check_invalid = TraceAudio() && failures < 16 && !v.trace_invalid_route;
    for (Output& o : v.outputs) {
        uint32_t channels = 0;
        float* dst = Destination(o.dest, master, channels);
        for (MapEntry& m : o.map) {
            if (m.in >= in_channels || m.out >= channels) continue;
            float gains[16]{};
            float increment = 0;
            if (XDK_XAudio_OutputRamp == 1) {
                const float delta = (m.volume - m.current) * (1.0f / kFrame);
                const float step4 = delta * 4.0f;
                const float step8 = step4 + step4;
                const float step12 = step8 + step4;
                increment = step8 + step8;
                // 82A4B6A0 advances four groups of four gains by 16 samples.
                for (uint32_t lane = 0; lane < 4; ++lane) {
                    gains[lane] = std::fma(float(lane), delta, m.current);
                    gains[lane + 4] = gains[lane] + step4;
                    gains[lane + 8] = gains[lane] + step8;
                    gains[lane + 12] = gains[lane] + step12;
                }
            }
            for (uint32_t s = 0; s < kFrame; s++) {
                const float sample = in[s * in_channels + m.in];
                const float gain = XDK_XAudio_OutputRamp == 1 ? gains[s % 16] : m.volume;
                float& destination = dst[s * channels + m.out];
                const float previous = destination;
                if (XDK_XAudio_OutputRamp == 1) {
                    destination = std::fma(sample, gain, destination);
                    gains[s % 16] += increment;
                } else destination += sample * gain;
                if (check_invalid && (!std::isfinite(sample * gain) || !std::isfinite(destination))) {
                    check_invalid = false;
                    v.trace_invalid_route = true;
                    failures++;
                    LOGR("audio-trace: route-first-nonfinite voice=%08X dest=%08X sample=%u channel=%u->%u input=%.9g mapGain=%.9g before=%.9g after=%.9g",
                         v.handle, o.dest ? o.dest->handle : 0, s, unsigned(m.in), unsigned(m.out), sample, gain, previous, destination);
                }
            }
            if (XDK_XAudio_OutputRamp == 1) m.current = m.volume;
        }
    }
}


#ifdef XAUDIO_FMA_DISPATCH
constexpr bool FmaFeatures(uint32_t ecx, uint64_t xcr) {
    return (ecx & 0x18001000u) == 0x18001000u && (xcr & 6) == 6;
}
__attribute__((target("xsave"))) uint64_t AudioXcr() { return _xgetbv(0); }
bool AudioFmaAvailable() {
    static const bool available = [] {
        uint32_t ecx = 0;
#ifdef _WIN32
        int registers[4]; __cpuid(registers, 1); ecx = uint32_t(registers[2]);
#else
        uint32_t eax, ebx, edx;
        if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
#endif
        return (ecx & 0x18001000u) == 0x18001000u && FmaFeatures(ecx, AudioXcr());
    }();
    return available;
}

// Counts are full kFrame=256 channel blocks. Integer inspection does not quiet NaNs.
float RoutePeak(const float* data, size_t count) {
    const __m128i sign = _mm_set1_epi32(0x7FFFFFFF);
    __m128i peak = _mm_setzero_si128();
    for (size_t i = 0; i < count; i += 4) {
        const auto value = _mm_and_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(data + i)), sign);
        const auto larger = _mm_cmpgt_epi32(value, peak);
        peak = _mm_or_si128(_mm_and_si128(larger, value), _mm_andnot_si128(larger, peak));
    }
    alignas(16) uint32_t values[4];
    _mm_store_si128(reinterpret_cast<__m128i*>(values), peak);
    const uint32_t bits = *std::max_element(values, values + 4);
    float result;
    std::memcpy(&result, &bits, sizeof(result));
    return bits >= 0x7F800000u ? std::numeric_limits<float>::infinity() : result;
}

bool FiniteRoute(Voice& v, const float* in, uint32_t in_channels, std::vector<float>& master) {
    if (in_channels > kMaxChannels) return false;
    double source = 0, destination = 0, contribution = 0;
    bool source_read = false;
    size_t maps = 0;
    for (auto& o : v.outputs) {
        if (o.map.size() > 65536 - maps) return false;
        maps += o.map.size();
        uint32_t channels = 0;
        float* dst = Destination(o.dest, master, channels);
        if (channels > kMaxChannels) return false;
        if (std::none_of(o.map.begin(), o.map.end(), [&](const MapEntry& m) {
                return m.in < in_channels && m.out < channels;
            })) continue;
        const auto& buffer = o.dest ? o.dest->mix : master;
        if (!in || !dst || buffer.size() < size_t(kFrame) * channels) return false;
        if (!source_read) {
            source = RoutePeak(in, size_t(kFrame) * in_channels);
            if (!std::isfinite(source)) return false;
            source_read = true;
        }
        const auto src_begin = reinterpret_cast<uintptr_t>(in), dst_begin = reinterpret_cast<uintptr_t>(dst);
        if (src_begin < dst_begin + size_t(kFrame) * channels * sizeof(float) &&
            dst_begin < src_begin + size_t(kFrame) * in_channels * sizeof(float)) return false;
        destination = std::max(destination, double(RoutePeak(dst, size_t(kFrame) * channels)));
        for (auto& m : o.map) {
            if (m.in >= in_channels || m.out >= channels) continue;
            // Covers subtraction, the 16 gain lanes and their 16 advances, including rounding.
            const double bound = 8 * (std::abs(double(m.current)) + std::abs(double(m.volume)));
            if (!(bound < std::numeric_limits<float>::max() / 4.0)) return false;
            contribution += source * bound;
        }
    }
    // Margin also covers accumulated rounding across the bounded number of maps.
    return destination + contribution < std::numeric_limits<float>::max() / 4.0;
}

__attribute__((target("fma"))) void RouteFma(Voice& v, const float* in, uint32_t channels, std::vector<float>& master) {
    // This finite-only, trace-disabled loop keeps the original Route and its failure budget intact.
    for (auto& output : v.outputs) {
        uint32_t destination_channels = 0;
        float* dst = Destination(output.dest, master, destination_channels);
        for (auto& map : output.map) {
            if (map.in >= channels || map.out >= destination_channels) continue;
            const float delta = (map.volume - map.current) * (1.0f / kFrame);
            const float step4 = delta * 4.0f;
            const float step8 = step4 + step4;
            const float step12 = step8 + step4;
            const float increment = step8 + step8;
            float gains[16];
            for (uint32_t lane = 0; lane < 4; ++lane) {
                gains[lane] = std::fma(float(lane), delta, map.current);
                gains[lane + 4] = gains[lane] + step4;
                gains[lane + 8] = gains[lane] + step8;
                gains[lane + 12] = gains[lane] + step12;
            }
            for (uint32_t s = 0; s < kFrame; ++s) {
                float& destination = dst[s * destination_channels + map.out];
                destination = std::fma(in[s * channels + map.in], gains[s % 16], destination);
                gains[s % 16] += increment;
            }
            map.current = map.volume;
        }
    }
}

void RouteForCpu(Voice& v, const float* in, uint32_t channels, std::vector<float>& master, bool fma) {
    if (fma && XDK_XAudio_OutputRamp == 1 && !TraceAudio()) {
        const uint32_t csr = _mm_getcsr();
        _mm_setcsr(csr | 0x1F80u);
        const bool finite = FiniteRoute(v, in, channels, master);
        _mm_setcsr(csr); // The optimization check must not change the mixer's FP state.
        if (finite) { RouteFma(v, in, channels, master); return; }
    }
    Route(v, in, channels, master);
}
#endif

void RouteAccelerated(Voice& v, const float* in, uint32_t channels, std::vector<float>& master) {
#ifdef XAUDIO_FMA_DISPATCH
    RouteForCpu(v, in, channels, master, AudioFmaAvailable());
#else
    Route(v, in, channels, master);
#endif
}

// buf comes back holding the reverb's output, the channel count returned
uint32_t RunReverb(Voice& v, std::vector<float>& buf) {
    Reverb& r = *v.reverb;
    uint32_t in = r.host->InChannels();
    uint32_t out = r.host->OutChannels();
    for (uint32_t s = 0; s < kFrame; s++) {
        for (uint32_t c = 0; c < in; c++) {
            float sum = 0;
            for (uint32_t k = c; k < v.channels; k += in) sum += buf[s * v.channels + k];
            r.in[s * in + c] = sum;
        }
    }
    r.host->Process(r.in.data(), r.out.data(), kFrame);
    if (TraceAudio() && !r.trace_failed) {
        const Signal output = Measure(r.out, out);
        if (output.invalid) {
            r.trace_failed = true;
            static uint32_t failures = 0;
            if (failures++ < 8) {
                const Signal input = Measure(r.in, in);
                LOGR("audio-trace: reverb-first-nonfinite voice=%08X inputPeak=%.9g outputPeak=%.9g invalid=%u->%u channels=%u->%u",
                     v.handle, input.Max(), output.Max(), input.invalid, output.invalid, in, out);
                TraceReverb(r, v.handle, "failed-params");
            }
        }
    }
    buf = r.out;
    return out;
}

// a source voice's frame, rendered under g_lock and run through its effect outside it
struct Rendered {
    uint32_t handle;
    uint32_t channels;
    std::vector<std::shared_ptr<GuestEffect>> effects;
    std::vector<float> samples;
    bool trace = false;
};

// a frame of the whole graph into the 5.1 master; effect code runs without g_lock, as it may wait on title locks whose
// holders call the engine
void MixFrame(PPCContext& ctx, float* out) {
    static uint32_t trace_frames = 0, trace_passes = 0, active_passes = 0, idle_passes = 0;
    static uint32_t active_limit = 64, idle_limit = 8;
    bool trace = false;
    std::vector<Rendered> sources;
    {
        std::lock_guard lock(g_lock);
        if (TraceAudio() && diag::g_audio_trace_request.exchange(false)) {
            trace_frames = trace_passes = active_passes = idle_passes = 0;
            active_limit = 8; idle_limit = 2;
            g_trace_queued_stops = g_trace_empty_stops = 0;
            LOGR("audio-trace: rearmed by F3 activeLimit=%u idleLimit=%u", active_limit, idle_limit);
        }
        const bool sample_trace = TraceAudio() && (++trace_frames % 1024 == 1) &&
                                  (active_passes < active_limit || idle_passes < idle_limit);
        uint32_t total = 0, started = 0, pending = 0, queued = 0;
        uint32_t active_types[5]{}, audible_types[5]{};
        bool source_signal = false;
        for (Voice* v : g_order) {
            if (XDK_XAudio_OutputRamp != 1 && v->ending && v->packets.empty()) {
                v->started = false;
                v->ending = false;
            }
            if (sample_trace && v->source) {
                total++;
                started += v->started;
                pending += v->pending;
                queued += !v->packets.empty();
            }
            if (!v->source) continue;
            if (XDK_XAudio_OutputRamp == 1) {
                if (!ProcessActive(*v)) continue;
            } else if (!v->started || v->packets.empty()) continue;
            Rendered r{v->handle, v->channels, v->effects, std::vector<float>(size_t(kFrame) * v->channels, 0.0f)};
            if (v->started) RenderSource(*v, r.samples.data());
            if (XDK_XAudio_OutputRamp == 1) {
                v->source_state &= ~2u;
                if (v->started) {
                    if (v->packets.empty() && !v->ending) v->source_state |= 0x10;
                    else v->source_state &= ~0x10u;
                }
                if ((v->source_state & 4) && (!v->source_fade_left || (v->source_state & 0x10))) {
                    v->source_state &= ~0x57u;
                    v->started = false;
                }
            }
            if (XDK_XAudio_OutputRamp == 1 && v->started && v->ending && v->packets.empty()) {
                v->started = false;
                v->source_state &= ~0x57u;
                if (!v->tail_pending) Deactivate(*v, false);
            }
            TraceInvalidVoice(*v, "source-first-nonfinite", 1, r.samples, r.channels);
            if (sample_trace) {
                const Signal signal = Measure(r.samples, r.channels);
                source_signal |= signal.Max() > 0 || signal.invalid;
                if (v->type < 5) {
                    active_types[v->type]++;
                    audible_types[v->type] += signal.Max() > 0;
                }
            }
            sources.push_back(std::move(r));
        }
        // Keep idle menu time from consuming the gameplay diagnostics. Both budgets stay bounded.
        if (sample_trace) {
            uint32_t& passes = source_signal ? active_passes : idle_passes;
            if (passes < (source_signal ? active_limit : idle_limit)) {
                passes++;
                trace_passes++;
                trace = true;
            }
        }
        if (trace) {
            uint32_t detail_budget = 16, stopped_budget = 8;
            for (Rendered& r : sources) {
                if (!detail_budget) break;
                if (Voice* v = Find(r.handle)) {
                    detail_budget--;
                    r.trace = true;
                    TraceVoice(*v, "source", r.samples, r.channels);
                }
            }
            for (Voice* v : g_order) {
                if (!stopped_budget) break;
                if (v->source && !v->started && !v->packets.empty()) {
                    stopped_budget--;
                    TraceVoice(*v, "queued-stopped", {}, v->channels, true);
                }
            }
            LOGR("audio-trace: frame=%u pass=%u activePass=%u idlePass=%u sources=%u started=%u deferred=%u queued=%u "
                       "activeTypes=%u,%u,%u,%u,%u nonzeroTypes=%u,%u,%u,%u,%u",
                       trace_frames, trace_passes, active_passes, idle_passes, total, started, pending, queued,
                       active_types[0], active_types[1], active_types[2], active_types[3], active_types[4],
                       audible_types[0], audible_types[1], audible_types[2], audible_types[3], audible_types[4]);
        }
    }
    {
        std::lock_guard lock(g_effect_lock);
        for (Rendered& r : sources)
            for (auto& effect : r.effects)
                if (effect->enabled && effect->object) RunEffect(ctx, *effect, r.samples, r.channels, r.trace, r.handle);
    }
    std::vector<float> master(size_t(kFrame) * kMasterChannels, 0.0f);
    std::vector<uint32_t> submixes;
    {
        std::lock_guard lock(g_lock);
        for (Voice* v : g_order) {
            if (v->source) continue;
            std::fill(v->mix.begin(), v->mix.end(), 0.0f);
        }
        // A submix can feed one created earlier. Process senders before their destinations.
        std::unordered_set<Voice*> visited;
        auto visit = [&](auto&& self, Voice* v) -> void {
            if (!visited.insert(v).second) return;
            for (const Output& output : v->outputs)
                if (output.dest && !output.dest->source) self(self, output.dest);
            submixes.push_back(v->handle);
        };
        for (Voice* v : g_order)
            if (!v->source) visit(visit, v);
        std::reverse(submixes.begin(), submixes.end());
        for (const Rendered& r : sources)
            if (Voice* v = Find(r.handle)) {
                if (r.trace) TraceVoice(*v, "source-route", r.samples, r.channels, true);
                RouteAccelerated(*v, r.samples.data(), r.channels, master);
            }
    }
    uint32_t submix_budget = trace ? 16 : 0;
    uint32_t generator_budget = trace ? 8 : 0;
    uint32_t submix_nonzero_in = 0, submix_nonzero_out = 0, submix_generators = 0, submix_traced = 0;
    for (uint32_t handle : submixes) {
        std::vector<float> buf;
        std::vector<std::shared_ptr<GuestEffect>> effects;
        uint32_t channels;
        bool trace_submix = false;
        {
            std::lock_guard lock(g_lock);
            Voice* v = Find(handle);
            if (!v) continue;
            if (XDK_XAudio_OutputRamp == 1 && !ProcessActive(*v)) continue;
            buf = v->mix;
            channels = v->channels;
            effects = v->effects;
            TraceInvalidVoice(*v, "submix-input-first-nonfinite", 2, buf, channels);
            if (trace) {
                const Signal signal = Measure(buf, channels);
                const bool generator = std::any_of(effects.begin(), effects.end(), [](const auto& effect) {
                    return effect->id == 5 || effect->id == 6;
                });
                submix_nonzero_in += signal.Max() > 0;
                submix_generators += generator;
                // Silent pool voices must not exhaust the budget before the audible and generator chains.
                uint32_t& budget = generator ? generator_budget : submix_budget;
                trace_submix = budget && (generator || signal.Max() > 0 || signal.invalid);
                if (trace_submix) budget--;
            }
            if (trace_submix) TraceVoice(*v, "submix-in", buf, channels);
            if (v->reverb && v->reverb->enabled) channels = RunReverb(*v, buf);
        }
        {
            std::lock_guard lock(g_effect_lock);
            for (auto& effect : effects)
                if (effect->enabled && effect->object) RunEffect(ctx, *effect, buf, channels, trace_submix, handle);
        }
        std::lock_guard lock(g_lock);
        if (Voice* v = Find(handle)) {
            for (float& x : buf) x *= v->volume;
            TraceInvalidVoice(*v, "submix-output-first-nonfinite", 4, buf, channels);
            if (trace) {
                const Signal signal = Measure(buf, channels);
                submix_nonzero_out += signal.Max() > 0;
                if (!trace_submix && submix_budget && (signal.Max() > 0 || signal.invalid)) {
                    submix_budget--;
                    trace_submix = true;
                }
            }
            if (trace_submix) {
                submix_traced++;
                TraceVoice(*v, "submix-route", buf, channels, true);
            }
            RouteAccelerated(*v, buf.data(), channels, master);
        }
    }
    {
        std::lock_guard lock(g_lock);
        if (g_master)
            for (float& x : master) x *= g_master->volume;
    }
    if (trace) {
        const Signal signal = Measure(master, kMasterChannels);
        LOGR("audio-trace: submixes=%zu nonzeroIn=%u nonzeroOut=%u generatorChains=%u traced=%u",
             submixes.size(), submix_nonzero_in, submix_nonzero_out, submix_generators, submix_traced);
        LOGR("audio-trace: master peaks FL=%.5g FR=%.5g C=%.5g LFE=%.5g BL=%.5g BR=%.5g nonfinite=%u",
             signal.peak[0], signal.peak[1], signal.peak[2], signal.peak[3], signal.peak[4], signal.peak[5], signal.invalid);
    }
    std::copy(master.begin(), master.end(), out);
}

void RunDone(PPCContext& ctx, const std::vector<Done>& done) {
    if (done.empty()) return;
    uint32_t info = mem::AllocSystem(kDoneInfoBytes);
    for (const Done& d : done) {
        W32(info, d.context);
        W32(info + 4, d.packet);
        W32(info + 8, d.status);
        CallGuest(ctx, d.fn, {info});
    }
    mem::FreeSystem(info);
}

void RunCallbacks(PPCContext& ctx) {
    std::vector<Callback> list;
    {
        std::lock_guard lock(g_lock);
        for (auto& [h, c] : g_callbacks) list.push_back(c);
    }
    for (const Callback& c : list) CallGuest(ctx, c.fn, {c.context});
}

// the host side: a frame at a time into the host's voice, keeping a few frames queued; the clock paces it without
// a device
void StartMixer() {
    StartHostThread("xaudio", [](PPCContext& ctx) {
        bool host = audio::OpenOutput();
        static_assert(kMasterChannels == audio::kChannels);
        std::vector<float> frame(size_t(kFrame) * kMasterChannels);
        uint32_t target = kQueueMin;
        uint32_t starves = 0;
        bool primed = false, starving = false;
        auto deadline = std::chrono::steady_clock::now();
        for (;;) {
            if (host) {
                uint32_t queued = audio::QueuedBuffers();
                if (queued) starving = false;
                if (queued >= kQueueMin) primed = true;
                if (!queued && primed && !starving) {
                    starving = true;
                    if (TraceAudio() && starves++ < 32)
                        LOGR("audio-trace: host queue empty episode=%u target=%u", starves, target);
                }
                if (queued == 0 && target < kQueueMax) target++;
                if (queued >= target) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                    continue;
                }
            } else {
                deadline += std::chrono::microseconds(1000000ull * kFrame / kRate);
                std::this_thread::sleep_until(deadline);
            }
            RunCallbacks(ctx);
            MixFrame(ctx, frame.data());
            audio::MixRenderClients(ctx, frame.data());
            std::vector<Done> done;
            {
                std::lock_guard lock(g_lock);
                done.swap(g_done);
            }
            RunDone(ctx, done);
            audio::Submit(frame.data(), kFrame);
        }
    });
}

// every stream's channels; libavcodec splits the packets between streams of two channels, an odd one last
uint32_t XmaChannels(uint32_t init) {
    uint32_t streams = R8(init + kXmaStreams);
    uint32_t total = 0;
    for (uint32_t i = 0; i < streams; i++) {
        uint32_t channels = R8(init + kXmaStream + i * kXmaStreamBytes + kXmaStreamChannels);
        if (channels == 1 && i + 1 < streams) LOGR("xaudio: XMA voice with a mono stream before its last one");
        total += channels;
    }
    return total;
}

// Voices are guest objects shaped like the library's: titles that inline a wrapper call the voice's methods through
// its vtables, which hold the wrappers the host replaces

struct Slot {
    uint32_t offset;
    uint32_t fn;
};

uint32_t MakeVtable(const std::vector<Slot>& slots) {
    uint32_t vt = mem::AllocSystem(kVtableBytes);
    std::memset(HostPtr(vt), 0, kVtableBytes);
    for (const Slot& s : slots)
        if (s.offset < kVtableBytes) W32(vt + s.offset, s.fn);
    return vt;
}

void SetEffectStateMethod(PPCContext& ctx, uint8_t*);
void GetFormatMethod(PPCContext& ctx, uint8_t*);
void SubmitBufferMethod(PPCContext& ctx, uint8_t*);

std::vector<Slot> VoiceSlots() {
    std::vector<Slot> s;
#ifdef SUB_XAudioVoice_AddRef
    s.push_back({XDK_XAudioVoiceSlot_AddRef, SYM(XAudioVoice_AddRef)});
#endif
#ifdef SUB_XAudioVoice_Release
    s.push_back({XDK_XAudioVoiceSlot_Release, SYM(XAudioVoice_Release)});
#endif
    // titles that inline it leave no wrapper to point at
    s.push_back({XDK_XAudioVoiceSlot_SetEffectState, dispatch::HostThunk(SetEffectStateMethod)});
    s.push_back({XDK_XAudioVoiceSlot_GetFormat, dispatch::HostThunk(GetFormatMethod)});
#ifdef SUB_XAudioVoice_SetEffectParam
    s.push_back({XDK_XAudioVoiceSlot_SetEffectParam, SYM(XAudioVoice_SetEffectParam)});
#endif
#ifdef SUB_XAudioVoice_GetEffectParam
    s.push_back({XDK_XAudioVoiceSlot_GetEffectParam, SYM(XAudioVoice_GetEffectParam)});
#endif
#ifdef SUB_XAudioVoice_SetVoiceOutput
    s.push_back({XDK_XAudioVoiceSlot_SetVoiceOutput, SYM(XAudioVoice_SetVoiceOutput)});
#endif
#ifdef SUB_XAudioVoice_SetVoiceFormat
    s.push_back({XDK_XAudioVoiceSlot_SetVoiceFormat, SYM(XAudioVoice_SetVoiceFormat)});
#endif
#ifdef SUB_XAudioVoice_SetVoiceOutputVolume
    s.push_back({XDK_XAudioVoiceSlot_SetVoiceOutputVolume, SYM(XAudioVoice_SetVoiceOutputVolume)});
#endif
#ifdef SUB_XAudioVoice_GetVoiceState
    s.push_back({XDK_XAudioVoiceSlot_GetVoiceState, SYM(XAudioVoice_GetVoiceState)});
#endif
#ifdef SUB_XAudioVoice_Stop
    s.push_back({XDK_XAudioVoiceSlot_Stop, SYM(XAudioVoice_Stop)});
#endif
#ifdef SUB_XAudioVoice_SetVolume
    s.push_back({XDK_XAudioVoiceSlot_SetVolume, SYM(XAudioVoice_SetVolume)});
#endif
    return s;
}

std::vector<Slot> SourceSlots() {
    std::vector<Slot> s;
#ifdef SUB_XAudioSourceVoice_SubmitPacket
    s.push_back({XDK_XAudioSourceSlot_SubmitPacket, SYM(XAudioSourceVoice_SubmitPacket)});
#endif
    s.push_back({XDK_XAudioSourceSlot_SubmitBuffer, dispatch::HostThunk(SubmitBufferMethod)});
#ifdef SUB_XAudioSourceVoice_Discontinuity
    s.push_back({XDK_XAudioSourceSlot_Discontinuity, SYM(XAudioSourceVoice_Discontinuity)});
#endif
#ifdef SUB_XAudioSourceVoice_GetPacketPosition
    s.push_back({XDK_XAudioSourceSlot_GetPacketPosition, SYM(XAudioSourceVoice_GetPacketPosition)});
#endif
#ifdef SUB_XAudioSourceVoice_SetPacketPosition
    s.push_back({XDK_XAudioSourceSlot_SetPacketPosition, SYM(XAudioSourceVoice_SetPacketPosition)});
#endif
#ifdef SUB_XAudioSourceVoice_SetPacketLoopCount
    s.push_back({XDK_XAudioSourceSlot_SetPacketLoopCount, SYM(XAudioSourceVoice_SetPacketLoopCount)});
#endif
#ifdef SUB_XAudioSourceVoice_GetStreamPosition
    s.push_back({XDK_XAudioSourceSlot_GetStreamPosition, SYM(XAudioSourceVoice_GetStreamPosition)});
#endif
#ifdef SUB_XAudioSourceVoice_SetPitch
    s.push_back({XDK_XAudioSourceSlot_SetPitch, SYM(XAudioSourceVoice_SetPitch)});
#endif
#ifdef SUB_XAudioSourceVoice_SetFrequencyScale
    s.push_back({XDK_XAudioSourceSlot_SetFrequencyScale, SYM(XAudioSourceVoice_SetFrequencyScale)});
#endif
    return s;
}

// a build without the source part's place keeps plain handles
void ShapeVoice(uint32_t h) {
    XDK_VALUE kSourcePart = XDK_XAudio_VoiceSourcePart;
    if (kSourcePart == xdk::kUnknown) return;
    static const uint32_t voice_vtable = MakeVtable(VoiceSlots());
    static const uint32_t source_vtable = MakeVtable(SourceSlots());
    W32(h, voice_vtable);
    W32(h + kSourcePart, h + kSourcePartAt);
    W32(h + kSourcePartAt, source_vtable);
}

uint32_t NewHandle() {
    uint32_t h = mem::AllocSystem(kHandleBytes);
    if (!h) return 0;
    std::memset(HostPtr(h), 0, kHandleBytes);
    ShapeVoice(h);
    return h;
}

void Remove(uint32_t handle) {
    Voice* v = Find(handle);
    if (!v) return;
    if (v == g_master) g_master = nullptr;
    uint32_t h = v->handle;
    for (Voice* o : g_order)
        std::erase_if(o->outputs, [v](const Output& out) { return out.dest == v; });
    g_order.erase(std::remove(g_order.begin(), g_order.end(), v), g_order.end());
    g_voices.erase(h);
    mem::FreeSystem(h);
}

struct RetiredEffects {
    struct Source {
        std::unique_ptr<audio::XmaDecoder> decoder;
        std::vector<float> pcm;
    };
    std::vector<std::shared_ptr<GuestEffect>> effects;
    Source first;
    std::vector<Source> additional;

    void Hold(Voice& v) {
        effects.insert(effects.end(), v.effects.begin(), v.effects.end());
        if (!v.xma && !v.pcm.capacity()) return;
        // A packet boundary clears the sample count but keeps its backing
        // allocation. Move both owners, including on cascaded final releases.
        Source& source = first.decoder || first.pcm.capacity() ? additional.emplace_back() : first;
        source.decoder = std::move(v.xma);
        source.pcm.swap(v.pcm);
    }
    void Release(PPCContext& ctx) {
        first = {};
        additional.clear();
        for (auto& effect : effects) ReleaseEffect(ctx, *effect);
    }
};

// The mixer reads decoded samples under g_lock. Unlink the voice here, then
// release its sample storage, decoder and guest effects after dropping g_lock.
uint32_t ReleaseVoice(Voice& v, RetiredEffects& retired) {
    if (v.refs != 1) return --v.refs;
    retired.Hold(v);
    --v.refs;
    if (XDK_XAudio_OutputRamp == 1) Deactivate(v, true);
    auto outputs = std::move(v.outputs);
    Remove(v.handle);
    if (XDK_XAudio_OutputRamp == 1)
        for (const Output& output : outputs)
            if (output.dest) ReleaseVoice(*output.dest, retired);
    return 0;
}

void RetainOutputs(const std::vector<Output>& outputs) {
    if (XDK_XAudio_OutputRamp == 1)
        for (const Output& output : outputs)
            if (output.dest) ++output.dest->refs;
}

void ReplaceOutputs(Voice& v, std::vector<Output> outputs, RetiredEffects& retired) {
    if (XDK_XAudio_OutputRamp == 1 && v.active && TraceAudio()) {
        std::unordered_map<Voice*, int> balance;
        for (const auto& output : v.outputs) ++balance[output.dest];
        for (const auto& output : outputs) --balance[output.dest];
        const bool changed = std::any_of(balance.begin(), balance.end(), [](const auto& item) { return item.second != 0; });
        static uint32_t notices = 0;
        if (changed && notices++ < 16) {
            LOGR("audio-trace: active-output-rebind voice=%08X oldOutputs=%zu newOutputs=%zu; native activity references remain unchanged",
                 v.handle, v.outputs.size(), outputs.size());
            for (size_t i = 0; i < std::min<size_t>(v.outputs.size(), 4); ++i)
                LOGR("audio-trace: active-output-rebind old=%zu dest=%08X", i, v.outputs[i].dest ? v.outputs[i].dest->handle : 0);
            for (size_t i = 0; i < std::min<size_t>(outputs.size(), 4); ++i)
                LOGR("audio-trace: active-output-rebind new=%zu dest=%08X", i, outputs[i].dest ? outputs[i].dest->handle : 0);
        }
    }
    RetainOutputs(outputs);
    auto previous = std::move(v.outputs);
    v.outputs = std::move(outputs);
    // Native C570 changes object references only, not +28 active references.
    if (XDK_XAudio_OutputRamp == 1)
        for (const Output& output : previous)
            if (output.dest) ReleaseVoice(*output.dest, retired);
}

template <typename F>
uint64_t WithVoice(uint32_t handle, F f) {
    std::lock_guard lock(g_lock);
    Voice* v = Find(handle);
    return v ? f(*v) : kInvalidArg;
}

// (voice, effect, state): 0 bypasses it
uint64_t SetEffectState(const kernel::Args& a) {
    uint32_t index = a[1];
    uint32_t state = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        if (v.reverb && v.reverb->index == index) v.reverb->enabled = state != 0;
        for (auto& effect : v.effects)
            if (effect->index == index) effect->enabled = state != 0;
        return kOk;
    });
}

std::shared_ptr<GuestEffect> FindEffect(uint32_t handle, uint32_t index) {
    std::lock_guard lock(g_lock);
    if (Voice* v = Find(handle))
        for (auto& effect : v->effects)
            if (effect->index == index) return effect;
    return nullptr;
}

uint64_t EffectParam(PPCContext& ctx, GuestEffect& effect, const kernel::Args& a, uint32_t slot) {
    std::lock_guard lock(g_effect_lock);
    if (!effect.object || !a[4]) return kInvalidArg;
    if (TraceAudio() && slot == kEffectSetParam && !effect.trace_failed) {
        effect.trace_param = a[2];
        effect.trace_type = a[3];
        effect.trace_caller = uint32_t(ctx.lr);
        uint32_t data = a[3] == 3 ? R32(a[4]) : a[4];
        effect.trace_bytes = a[3] == 3 ? R32(a[4] + 4) : 4;
        std::fill(std::begin(effect.trace_words), std::end(effect.trace_words), 0);
        if (data)
            for (uint32_t i = 0; i < std::min(effect.trace_bytes / 4, 16u); i++) effect.trace_words[i] = R32(data + i * 4);
    }
    return CallGuest(ctx, R32(R32(effect.object) + slot), {effect.object, a[2], a[3], a[4]});
}

void SetEffectStateMethod(PPCContext& ctx, uint8_t*) { ctx.r[3] = SetEffectState(kernel::Args{ctx}); }

// (voice, 8 bytes out): {u8 type, u8 channels, u16 0, u32 rate}
void GetFormatMethod(PPCContext& ctx, uint8_t*) {
    uint32_t out = uint32_t(ctx.r[4]);
    ctx.r[3] = WithVoice(uint32_t(ctx.r[3]), [&](Voice& v) {
        W8(out, v.format_channels ? v.format_type : v.type);
        W8(out + 1, uint8_t(v.format_channels ? v.format_channels : v.channels));
        W16(out + 2, 0);
        W32(out + 4, v.format_channels ? v.format_rate : v.rate);
        return kOk;
    });
}

// (source part, {buffer, bytes, loops, loop start, loop end, ...}, flags)
void SubmitBufferMethod(PPCContext& ctx, uint8_t*) {
    uint32_t p = uint32_t(ctx.r[4]);
    uint32_t flags = uint32_t(ctx.r[5]);
    ctx.r[3] = WithVoice(uint32_t(ctx.r[3]), [&](Voice& v) {
        Packet k;
        k.buffer = Virtual(R32(p + kPacketBuffer));
        k.bytes = R32(p + kPacketBytes);
        k.loops = R32(p + kPacketLoops);
        if (k.loops > kMaxLoops) k.loops = kLoopForever;
        k.loop_start = R32(p + kPacketLoopStart);
        k.loop_end = R32(p + kBufferLoopEnd);
        k.context = R32(p + kBufferPacketContext);
        if (!k.buffer || !k.bytes) return kInvalidArg;
        v.packets.push_back(k);
        v.ending = (flags & kSubmitLast) != 0;
        if (XDK_XAudio_OutputRamp == 1)
            v.source_state = (v.source_state & ~0x18u) | (v.ending ? 8 : 0);
        return kOk;
    });
}

// (voice, flags): one already playing stays as it is; a title without the deferred start call starts at once
uint64_t Start(uint32_t handle, uint32_t flags) {
#ifndef SUB_XAudioStartDeferredVoices
    flags &= ~kStartDeferred;
#endif
    return WithVoice(handle, [&](Voice& v) {
        if (XDK_XAudio_OutputRamp != 1) v.ending = false;
        if (v.started && !(XDK_XAudio_OutputRamp == 1 && v.source && (v.source_state & 4))) return kOk;
        v.pending = (flags & kStartDeferred) != 0;
        v.started = !v.pending;
        if (XDK_XAudio_OutputRamp == 1 && v.started) {
            if (v.source) v.source_state = (v.source_state & ~7u) | 3;
            Activate(v);
        }
        return kOk;
    });
}

}  // namespace

// Engine

// (init, flags): the library's effect table is the title's to keep, the host mixer knows its reverb
HLE_FUNC(XAudioInitialize) {
    std::lock_guard lock(g_lock);
    auto load_effects = [](uint32_t table) {
        uint32_t count = table ? R8(table) : 0;
        uint32_t entries = table ? R32(table + 4) : 0;
        for (uint32_t i = 0; i < count && entries; i++) {
            uint32_t entry = entries + i * 12;
            uint8_t id = R8(entry);
            // IDs 0..3 are the library's built-ins, including the host reverb.
            if (id > kReverbEffect) g_effect_create[id] = R32(entry + kRegisteredCreate);
        }
    };
    if (!g_engine_refs) {
#ifdef SYM_XAudioExtensionEffects
        // XHV adds its built-ins before the title's entries, which take precedence.
        load_effects(SYM(XAudioExtensionEffects));
#endif
        if (a[0] && XDK_XAudio_InitializeEffects != xdk::kUnknown)
            load_effects(R32(a[0] + XDK_XAudio_InitializeEffects));
    }
    g_engine_refs++;
    audio::EnsureMixer();
    return kOk;
}

#ifdef SUB_XAudioShutDown
HLE_FUNC(XAudioShutDown) {
    std::lock_guard lock(g_lock);
    if (g_engine_refs) g_engine_refs--;
    return kOk;
}
#endif

#ifdef SUB_XAudioGetMasteringVoice
// (voice out): a guest object for its methods, what reaches it is the master mix
HLE_FUNC(XAudioGetMasteringVoice) {
    std::lock_guard lock(g_lock);
    if (!g_engine_refs) return kFail;
    if (!g_master) {
        auto v = std::make_unique<Voice>();
        v->channels = kMasterChannels;
        v->handle = NewHandle();
        if (!v->handle) return kFail;
        g_master = v.get();
        g_voices[v->handle] = std::move(v);
    }
    W32(a[0], g_master->handle);
    return kOk;
}
#endif

#ifdef SUB_XAudioStartDeferredVoices
HLE_FUNC(XAudioStartDeferredVoices) {
    std::lock_guard lock(g_lock);
    for (Voice* v : g_order) {
        if (XDK_XAudio_OutputRamp == 1 && v->pending) {
            if (v->source) v->source_state = (v->source_state & ~7u) | 3;
            Activate(*v);
        }
        v->started = v->started || v->pending;
        v->pending = false;
    }
    return kOk;
}
#endif

#ifdef SUB_XAudioRegisterRenderCallback
// (flags, fn, context, handle out): fn(context) each frame before it mixes
HLE_FUNC(XAudioRegisterRenderCallback) {
    std::lock_guard lock(g_lock);
    uint32_t h = g_next_callback++;
    g_callbacks[h] = {a[1], a[2]};
    if (a[3]) W32(a[3], h);
    return kOk;
}
#endif

#ifdef SUB_XAudioUnregisterRenderCallback
HLE_FUNC(XAudioUnregisterRenderCallback) {
    std::lock_guard lock(g_lock);
    g_callbacks.erase(a[0]);
    return kOk;
}
#endif

#ifdef SUB_XAudioRegisterEffects
// ({u8 count, entries of 12 bytes {u8 id out, size, create}}): ids from 0x80 as the library hands them out
HLE_FUNC(XAudioRegisterEffects) {
    std::lock_guard lock(g_lock);
    uint32_t n = R8(a[0]);
    uint32_t e = R32(a[0] + 4);
    for (uint32_t i = 0; i < n && e; i++) {
        uint32_t entry = e + i * 12;
        uint8_t id = uint8_t(g_next_effect++);
        W8(entry, id);
        g_effect_create[id] = R32(entry + kRegisteredCreate);
    }
    return kOk;
}
#endif

#ifdef SUB_XAudioUnregisterEffects
HLE_FUNC(XAudioUnregisterEffects) { return kOk; }
#endif

// Voices

#ifdef SUB_XAudioCreateSourceVoice
// (init, voice out)
HLE_FUNC(XAudioCreateSourceVoice) {
    uint32_t init = a[0];
    auto v = std::make_unique<Voice>();
    v->source = true;
    if (XDK_XAudio_OutputRamp == 1) v->tail = 10;  // built-in source GetInfo, 82A4A640
    v->type = R8(init + kSourceType);
    if (v->type == kTypePcm || v->type == kTypePcm8 || v->type == kTypeFloat) {
        v->channels = R8(init + kPcmChannels);
        v->rate = R32(init + kPcmRate);
    } else if (v->type == kTypeXma) {
        v->channels = XmaChannels(init);
        v->rate = R32(init + kXmaStream);
        if (!v->channels || v->channels > kMaxChannels) return kInvalidArg;
        v->xma = std::make_unique<audio::XmaDecoder>(v->rate, v->channels);
    } else {
        LOGE("xaudio: source voice type %u not understood", v->type);
        return kInvalidArg;
    }
    if (!v->channels || v->channels > kMaxChannels || !v->rate) return kInvalidArg;
#ifdef SUB_XAudioVoice_SetVoiceFormat
    v->format_type = uint8_t(kTypeFloat);
    v->format_channels = v->channels;
    v->format_rate = kRate;
#endif
    ReadEffects(ctx, *v, R32(init + kSourceEffects));
    if (kSourceDoneCallback != xdk::kUnknown && kSourceDoneContext != xdk::kUnknown) {
        v->done_callback = R32(init + kSourceDoneCallback);
        v->done_context = R32(init + kSourceDoneContext);
    }
    std::unique_lock lock(g_lock);
    const uint32_t output = XDK_XAudio_SourceOutput != xdk::kUnknown ? R32(init + XDK_XAudio_SourceOutput) : 0;
    v->outputs = output ? ReadOutputs(output, v->channels) : DefaultOutputs(v->channels);
    uint32_t h = NewHandle();
    if (!h) {
        lock.unlock();
        for (auto& effect : v->effects) ReleaseEffect(ctx, *effect);
        return kFail;
    }
    v->handle = h;
    RetainOutputs(v->outputs);
    g_order.push_back(v.get());
    g_voices[h] = std::move(v);
    W32(a[1], h);
    return kOk;
}
#endif

#if defined(SUB_XAudioCreateSubmixVoice) || defined(SUB_XAudioCreateSubmixVoiceInner)
static uint32_t CreateSubmixVoice(PPCContext& ctx, uint32_t init, uint32_t voice_out) {
    auto v = std::make_unique<Voice>();
    v->channels = std::clamp<uint32_t>(R8(init + kSubmixChannels), 1, kMaxChannels);
    v->rate = XDK_XAudio_SubmixFixedRate != xdk::kUnknown ? XDK_XAudio_SubmixFixedRate : R32(init + kSubmixRate);
    if (v->rate != kRate) LOGR("xaudio: submix at %u Hz mixes at %u", v->rate, kRate);
    v->mix.assign(size_t(kFrame) * v->channels, 0.0f);
    if (uint32_t effect = R8(init + kSubmixEffectChannels)) v->effect_channels = effect;
    ReadEffects(ctx, *v, R32(init + kSubmixEffects));
    std::unique_lock lock(g_lock);
    uint32_t output = R32(init + kSubmixOutput);
    v->outputs = output ? ReadOutputs(output, v->channels) : DefaultOutputs(v->channels);
    uint32_t h = NewHandle();
    if (!h) {
        lock.unlock();
        for (auto& effect : v->effects) ReleaseEffect(ctx, *effect);
        return kFail;
    }
    v->handle = h;
    RetainOutputs(v->outputs);
    g_order.push_back(v.get());
    g_voices[h] = std::move(v);
    W32(voice_out, h);
    return kOk;
}
#endif

#ifdef SUB_XAudioCreateSubmixVoice
// (init, voice out)
HLE_FUNC(XAudioCreateSubmixVoice) { return CreateSubmixVoice(ctx, a[0], a[1]); }
#endif

#ifdef SUB_XAudioCreateSubmixVoiceInner
// (init, 0, voice out): the function XAudioCreateSubmixVoice wraps in its lock, called by titles that inline the wrapper
HLE_FUNC(XAudioCreateSubmixVoiceInner) { return CreateSubmixVoice(ctx, a[0], a[2]); }
#endif

#ifdef SUB_XAudioVoice_AddRef
HLE_FUNC(XAudioVoice_AddRef) {
    std::lock_guard lock(g_lock);
    Voice* v = Find(a[0]);
    return v ? ++v->refs : 0;
}
#endif

#ifdef SUB_XAudioVoice_Release
// the count left; the voice goes at 0
HLE_FUNC(XAudioVoice_Release) {
    RetiredEffects retired;
    uint32_t refs = 0;
    {
        std::lock_guard lock(g_lock);
        Voice* v = Find(a[0]);
        if (!v) return 0;
        refs = ReleaseVoice(*v, retired);
    }
    retired.Release(ctx);
    return refs;
}
#endif

#ifdef SUB_XAudioVoice_SetEffectState
HLE_FUNC(XAudioVoice_SetEffectState) { return SetEffectState(a); }
#endif

#ifdef SUB_XAudioVoice_SetEffectParam
// (voice, effect, param, type, value): the reverb's take type 3, {data, bytes}
HLE_FUNC(XAudioVoice_SetEffectParam) {
    constexpr uint32_t kTypeData = 3;
    constexpr uint32_t kReverbBytes = 0x30;
    uint32_t type = a[3];
    uint32_t value = a[4];
    if (auto effect = FindEffect(a[0], a[1])) return EffectParam(ctx, *effect, a, kEffectSetParam);
    return WithVoice(a[0], [&](Voice& v) {
        if (!v.reverb || type != kTypeData || !value || R32(value + 4) != kReverbBytes) return kOk;
        SetReverb(*v.reverb, a[2], R32(value), v.handle, uint32_t(ctx.lr));
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioVoice_GetEffectParam
HLE_FUNC(XAudioVoice_GetEffectParam) {
    if (auto effect = FindEffect(a[0], a[1])) return EffectParam(ctx, *effect, a, kEffectGetParam);
    if (TraceAudio()) {
        static std::atomic<uint32_t> misses = 0;
        if (misses.fetch_add(1) < 16)
            LOGR("audio-trace: get-effect-param-unhandled voice=%08X effect=%u param=%u type=%u value=%08X caller=%08X",
                 a[0], a[1], a[2], a[3], a[4], uint32_t(ctx.lr));
    }
    return kInvalidArg;
}
#endif

#ifdef SUB_XAudioVoice_SetVoiceOutput
// (voice, output)
HLE_FUNC(XAudioVoice_SetVoiceOutput) {
    uint32_t output = a[1];
    RetiredEffects retired;
    const auto result = WithVoice(a[0], [&](Voice& v) {
        const uint32_t channels = v.format_channels ? v.format_channels : v.channels;
        ReplaceOutputs(v, output ? ReadOutputs(output, channels) : DefaultOutputs(channels), retired);
        return kOk;
    });
    retired.Release(ctx);
    return result;
}
#endif

#ifdef SUB_XAudioVoice_SetVoiceFormat
// (voice, {u8 type, u8 channels, u16 padding, u32 rate}, outputs).
// Source packets keep their original format; submixes consume the new graph format.
HLE_FUNC(XAudioVoice_SetVoiceFormat) {
    uint32_t format = a[1];
    uint32_t output = a[2];
    if (!format) return kInvalidArg;
    uint32_t channels = R8(format + 1);
    if (!channels || channels > kMaxChannels) return kInvalidArg;
    RetiredEffects retired;
    const auto result = WithVoice(a[0], [&](Voice& v) {
        uint8_t type = R8(format);
        uint32_t rate = R32(format + 4);
        if (!v.source && XDK_XAudio_SubmixFixedRate != xdk::kUnknown) {
            type = uint8_t(kTypeFloat);
            rate = XDK_XAudio_SubmixFixedRate;
        }
        if (!rate || (&v == g_master && channels != kMasterChannels)) return kInvalidArg;
        if (!v.source && &v != g_master) {
            v.mix.assign(size_t(kFrame) * channels, 0.0f);
            v.type = type;
            v.channels = channels;
            v.rate = rate;
        }
        v.format_type = type;
        v.format_channels = channels;
        v.format_rate = rate;
        ReplaceOutputs(v, output ? ReadOutputs(output, channels) : DefaultOutputs(channels), retired);
        return kOk;
    });
    retired.Release(ctx);
    return result;
}
#endif

#ifdef SUB_XAudioVoice_SetVoiceOutputVolume
// (voice, {u8 count, entries of {u8 output, {u8 count, entries of {u8 map entry, f32 volume}}}})
HLE_FUNC(XAudioVoice_SetVoiceOutputVolume) {
    uint32_t vol = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        uint32_t n = R8(vol);
        uint32_t e = R32(vol + 4);
        for (uint32_t i = 0; i < n && e; i++) {
            uint32_t out = R8(e + i * 8);
            uint32_t channels = R32(e + i * 8 + 4);
            if (out >= v.outputs.size() || !channels) continue;
            std::vector<MapEntry>& map = v.outputs[out].map;
            uint32_t m = R8(channels);
            uint32_t ce = R32(channels + 4);
            for (uint32_t k = 0; k < m && ce; k++) {
                uint32_t idx = R8(ce + k * 8);
                if (idx < map.size()) {
                    map[idx].volume = GF(ce + k * 8 + 4);
                    if (XDK_XAudio_OutputRamp == 1 && !v.active) map[idx].current = map[idx].volume;
                }
            }
        }
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioVoice_GetVoiceState
// (voice, u8 state out): a started voice that ran dry still plays, as the console's waits for more packets
HLE_FUNC(XAudioVoice_GetVoiceState) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        uint8_t state = v.pending ? kStateStarted : 0;
        if (XDK_XAudio_OutputRamp == 1) {
            state |= v.source_state;
            if (v.active) state |= kStatePlaying;
            if (v.tail_pending) state |= 4;
        } else if (v.started) state = kStatePlaying | kStateStarted;
        W8(out, state);
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioVoice_GetVolume
HLE_FUNC(XAudioVoice_GetVolume) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        uint32_t bits;
        std::memcpy(&bits, &v.volume, 4);
        W32(out, bits);
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioVoice_SetVolume
// (voice, f1 volume): linear
HLE_FUNC(XAudioVoice_SetVolume) {
    float volume = float(a.Float(0));
    return WithVoice(a[0], [&](Voice& v) {
        v.volume = volume;
        if (XDK_XAudio_OutputRamp == 1 && v.source) v.source_target = volume;
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioVoice_Stop
// (voice, flags): the position stays for a later Start
HLE_FUNC(XAudioVoice_Stop) {
    return WithVoice(a[0], [&](Voice& v) {
        bool immediate = (a[1] & 1) != 0;
        if (XDK_XAudio_OutputRamp == 1 && v.source) {
            // Source Stop(0) retains active through its ten-block fade, except
            // during restart/underrun. The common voice then chooses its tail.
            immediate |= !(v.source_state & 1) || (v.source_state & 0x12) != 0;
            if (immediate) v.source_state &= ~0x57u;
            else if (!(v.source_state & 4)) { v.source_state |= 4; v.source_fade_left = 10; }
        }
        if (TraceAudio() && v.source && (v.started || v.pending)) {
            uint32_t& stops = v.packets.empty() ? g_trace_empty_stops : g_trace_queued_stops;
            if (stops++ < (v.packets.empty() ? 16u : 128u)) {
                const Packet p = v.packets.empty() ? Packet{} : v.packets.front();
                const uint32_t decoded = v.channels ? uint32_t(v.pcm.size() / v.channels) : 0;
                LOGR("audio-trace: stop voice=%08X caller=%08X type=%u rate=%u channels=%u started=%u "
                     "packets=%zu frame=%.3f played=%.3f gain=%.5g ending=%u decodedFrames=%u "
                     "decodedRemaining=%.3f xmaPackets=%u/%u packet=%08X bytes=%u loops=%u "
                     "callbackContext=%08X packetContext=%08X flags=%08X immediate=%u currentGain=%.9g targetGain=%.9g fadeLeft=%u",
                     v.handle, uint32_t(ctx.lr), unsigned(v.type), v.rate, v.channels, unsigned(v.started),
                     v.packets.size(), v.frame, v.played, v.volume, unsigned(v.ending), decoded,
                     std::max(0.0, double(decoded) - v.frame), v.xma_packet,
                     v.type == kTypeXma ? p.bytes / kXmaPacketBytes : 0, p.buffer, p.bytes, p.loops,
                     v.done_context, p.context, a[1], unsigned(immediate), v.source_gain, v.source_target, v.source_fade_left);
            }
        }
        if (XDK_XAudio_OutputRamp != 1 || !v.source || immediate) v.started = false;
        v.pending = false;
        if (XDK_XAudio_OutputRamp != 1) v.ending = false;
        if (XDK_XAudio_OutputRamp == 1) Deactivate(v, immediate);
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_Start
// (voice, flags)
HLE_FUNC(XAudioSourceVoice_Start) { return Start(a[0], a[1]); }
#endif

#ifdef SUB_XAudioSourceVoice_StartInner
// (voice, flags): the function Start wraps in its lock, called by titles that inline the wrapper
HLE_FUNC(XAudioSourceVoice_StartInner) { return Start(a[0], a[1]); }
#endif

#ifdef SUB_XAudioSourceVoice_Discontinuity
// no more packets follow: the voice stops when the queued ones are played; an empty queue leaves it as it is
HLE_FUNC(XAudioSourceVoice_Discontinuity) {
    return WithVoice(a[0], [](Voice& v) {
        if (!v.packets.empty()) {
            v.ending = true;
            if (XDK_XAudio_OutputRamp == 1) v.source_state |= 8;
        }
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_SubmitPacket
// (voice, packet, flags)
HLE_FUNC(XAudioSourceVoice_SubmitPacket) {
    uint32_t p = a[1];
    uint32_t flags = a[2];
    return WithVoice(a[0], [&](Voice& v) {
        Packet k;
        k.buffer = Virtual(R32(p + kPacketBuffer));
        k.bytes = R32(p + kPacketBytes);
        k.loops = R32(p + kPacketLoops);
        if (k.loops > kMaxLoops) k.loops = kLoopForever;
        uint32_t align = v.type == kTypeXma ? 1 : BlockAlign(v);
        k.loop_start = R32(p + kPacketLoopStart) / align;
        uint32_t length = R32(p + kPacketLoopLength) / align;
        k.loop_end = length ? k.loop_start + length : 0;
        if (kPacketContext != xdk::kUnknown) k.context = R32(p + kPacketContext);
        if (!k.buffer || !k.bytes) return kInvalidArg;
        v.packets.push_back(k);
        v.ending = (flags & kSubmitLast) != 0;
        if (XDK_XAudio_OutputRamp == 1)
            v.source_state = (v.source_state & ~0x18u) | (v.ending ? 8 : 0);
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_FlushPackets
// each packet's callback runs in the caller, as the console's does
HLE_FUNC(XAudioSourceVoice_FlushPackets) {
    std::vector<Done> done;
    uint64_t hr = WithVoice(a[0], [&](Voice& v) {
        DropPackets(v, kAborted, done);
        return kOk;
    });
    RunDone(ctx, done);
    return hr;
}
#endif

#ifdef SUB_XAudioSourceVoice_GetPacketPosition
// (voice, bytes out): into the current packet
HLE_FUNC(XAudioSourceVoice_GetPacketPosition) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        const double cursor = std::max(v.frame, double(std::max(v.boundary_end, 0)));
        W32(out, uint32_t(cursor) * BlockAlign(v));
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_SetPacketPosition
HLE_FUNC(XAudioSourceVoice_SetPacketPosition) {
    return WithVoice(a[0], [&](Voice& v) {
        if (v.type != kTypeXma) {
            // 4802's PCM slot40 reads the byte offset through r4 (82A58574).
            const uint32_t bytes = XDK_XAudio_PacketPositionPointer == 1 ? R32(a[1]) : a[1];
            v.frame = bytes / BlockAlign(v);
            v.input_cursor = uint32_t(v.frame);
            v.boundary_end = -1;
        }
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_SetPacketLoopCount
// (voice, count): the current packet's
HLE_FUNC(XAudioSourceVoice_SetPacketLoopCount) {
    uint32_t count = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        if (!v.packets.empty()) v.packets.front().loops = count > kMaxLoops ? kLoopForever : count;
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_GetStreamPosition
// (voice, samples out): since the voice was made
HLE_FUNC(XAudioSourceVoice_GetStreamPosition) {
    uint32_t out = a[1];
    return WithVoice(a[0], [&](Voice& v) {
        W32(out, uint32_t(v.played));
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_SetPitch
// (voice, f1 pitch): octaves
HLE_FUNC(XAudioSourceVoice_SetPitch) {
    float pitch = float(a.Float(0));
    return WithVoice(a[0], [&](Voice& v) {
        v.pitch = std::clamp(pitch, -4.0f, 4.0f);
        return kOk;
    });
}
#endif

#ifdef SUB_XAudioSourceVoice_SetFrequencyScale
// (voice, f1 ratio): the linear counterpart of SetPitch, sharing the same playback rate.
HLE_FUNC(XAudioSourceVoice_SetFrequencyScale) {
    float ratio = float(a.Float(0));
    if (!std::isfinite(ratio) || ratio <= 0) return kInvalidArg;
    return WithVoice(a[0], [&](Voice& v) {
        v.pitch = std::log2(ratio);
        return kOk;
    });
}
#endif

}  // namespace xaudio

void audio::EnsureMixer() { std::call_once(xaudio::g_started, xaudio::StartMixer); }

#endif
