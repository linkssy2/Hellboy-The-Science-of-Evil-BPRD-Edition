// The title's thread records what it draws and a render thread runs it on the renderer, one frame in flight as the
// console's back buffer allows. A draw's indices and vertices are read when it runs where fences keep them, copied when
// the title waits on a fence before then, else copied as recorded since the title may rewrite them at once; its
// registers and constants travel as the blocks that changed; textures are read when drawn. The renderer is swapped
// at a present with nothing left to run, when the setting names another or the GPU was lost.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <span>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <immintrin.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/state_equal.h"
#include "gpu/capture_content_probe.h"
#include "gpu/capture_span_cache.h"
#include "gpu/draw_snapshot.h"
#include "gpu/geometry_compare.h"
#include "gpu/geometry_trial.h"
#include "core/hitch_timing.h"
#include "gpu/tiling_replay.h"
#include "kernel/kernel.h"

namespace gpu {

namespace {

std::atomic<app::Renderer> active_renderer{app::Renderer::D3D12};

// State's banks
constexpr size_t kConstBytes = 512 * 16;
constexpr size_t kBoolBytes = 8 * 4;
constexpr size_t kLoopBytes = 32 * 4;
constexpr size_t kFetchBytes = 32 * 6 * 4;

constexpr uint64_t kNotEnded = UINT64_MAX;
// a renderer leaving answers its queries within this, and counts the rest as all seen
constexpr std::chrono::seconds kAnswerWait{1};
constexpr uint32_t kAllSeen = 1u << 24;  // more samples than any title target holds

// a State's banks in one place: regs, then the four from guest memory; they travel as the blocks that changed
enum : uint32_t { kRegs, kConsts, kBools, kLoops, kFetch, kBankCount };
constexpr uint32_t kRegBytes = sizeof(State::regs);
constexpr uint32_t kBankBytes[kBankCount] = {kRegBytes, kConstBytes, kBoolBytes, kLoopBytes, kFetchBytes};
constexpr uint32_t kBankAt[kBankCount] = {0, kRegBytes, kRegBytes + kConstBytes, kRegBytes + kConstBytes + kBoolBytes,
                                          kRegBytes + kConstBytes + kBoolBytes + kLoopBytes};
constexpr uint32_t kBankTotal = kBankAt[kFetch] + kFetchBytes;
constexpr uint32_t kBlock = 32;
static_assert(kBankTotal <= UINT16_MAX && kBoolBytes % kBlock == 0 && kRegBytes == 128 * kBlock);
static_assert(kConstBytes == 256 * kBlock && kFetchBytes <= 64 * kBlock);
static_assert(kBlock == Shader::kFetchBlockBytes && kLoopBytes % kBlock == 0 && kFetchBytes % kBlock == 0);
static_assert(std::is_trivially_copyable_v<State>);

constexpr uint64_t kNoConstants[4] = {};  // clears and resolves read none
constexpr uint64_t kNoFetches[1] = {};

struct Change {
    uint16_t at;  // byte offset in the banks, or UINT16_MAX in slot zero for a dense VS snapshot
    uint8_t bytes[kBlock];

    Change() = default;
    Change(uint16_t offset, const uint8_t* source) noexcept : at(offset) {
        std::memcpy(bytes, source, kBlock);
    }
};

// Consecutive draws normally change only a few blocks. Keep those changes in
// submission order, with room for an entire state before starting each draw.
// No reallocations while an earlier child or replay worker can see the data.
struct Command;
struct TiledChanges {
    static constexpr size_t kSlots = 192 * 1024;
    static constexpr size_t kMaxDraw = kBankTotal / kBlock;
    size_t used = 0;
    Change slots[kSlots];

    // Fixed storage for a single replay. Never grow or move an earlier
    // command while a render worker can hold its address.
    static constexpr size_t kDraws = 8192;
    static constexpr size_t kIndexBytes = 12u << 20;
    std::unique_ptr<Command[]> draws;
    std::unique_ptr<uint8_t[]> indices;
    size_t draw_count = 0;
    std::span<uint8_t> available;

    Change* Next() { return used <= kSlots - kMaxDraw ? slots + used : nullptr; }
};

// draws, clears and signals go to the render thread this many at a time; every other command at once
constexpr size_t kWakeBatch = 32;
constexpr size_t kRunBatch = 32;  // commands the render thread takes per lock
constexpr size_t kBatchDraws = 512;  // draws in a row it takes past that for a renderer recording them side by side
// D3D12 assigns one worker per 64 draws, up to seven. Divide long uninterrupted
// world passes in proportion to usable workers instead of leaving a serial tail.
constexpr size_t WorldGroupSize(size_t remaining) {
    if (remaining <= kBatchDraws) return remaining;
    const size_t groups = 1 + (remaining - 1) / kBatchDraws;
    const size_t workers = std::min(groups * 7, remaining / 64);
    return remaining * ((workers + groups - 1) / groups) / workers;
}
// Preserve a reusable working set while bounding historical payloads in either inactive pool.
constexpr size_t kFreePayloadBudget = size_t{2} * 1024 * 1024 * 1024;
constexpr uint32_t kSpins = 4096;  // pauses before a fence wait yields, about what a batch takes

enum class Op { Draw, Clear, Resolve, TileReplay, EarlyTile, Copy, CpuRead, Present, GammaRamp, BeginQuery, EndQuery, Poll,
                BeginQueryExtended, EndQueryExtended, PollExtended, Signal, Job };

// The parent retains every command and immutable payload until both tiles retire.
// Only this fixed pointer list crosses the queue while the producer is appending.
struct EarlyTile {
    using Clock = std::chrono::steady_clock;
    std::array<Rect, 2> tiles;
    std::array<const Command*, kBatchDraws + 2> commands; // clear, one group, lookahead
    Clock::time_point sealed; // producer, read only after EndTiling queues the parent
    Clock::time_point started, completed; // renderer only
    bool submitted = false;
};

// Copy's empty-destination form only registers future CPU readbacks. Backends
// retain the owned fetch descriptor; it transfers no pixels and waits on no GPU
// work. Keep actual transfers distinct so replay never silently repeats them.
bool IsCpuRead(const CopyArgs& a) {
    auto empty = [](const Rect& r) { return !r.x1 && !r.y1 && !r.x2 && !r.y2; };
    return std::all_of(std::begin(a.dst), std::end(a.dst), [](uint32_t v) { return !v; }) &&
           empty(a.src_rect) && empty(a.dst_rect);
}

struct Command {
    // Heap children follow the usual free list. A child in the parent's
    // array is released at retirement, or cleared here if recording fails.
    struct ChildDelete {
        ChildDelete(std::default_delete<Command> = {}) {}
        void operator()(Command* c) const noexcept {
            if (c->in_array) *c = Command{};
            else delete c;
        }
    };
    using Child = std::unique_ptr<Command, ChildDelete>;
    Op op = Op::Draw;
    bool in_array = false;
    bool segmented = false;  // immutable parent spans, with indices owned by the command or its parent
    bool capture_accounted = false;  // queue_lock_; included in pending/queued/running arena totals
    uint64_t seq = 0;
    StateRest state;              // all but regs and the banks
    uint32_t banks = 0;           // bit per bank the state has
    uint16_t change_count = 0;  // at most one entry per bank block
    uint8_t actor_attributes = 0;  // nonzero for descriptors shared within this tiled parent
    std::vector<Change> change_slots;
    Change* tiled_changes = nullptr;  // child view, valid until parent retirement
    std::span<const Change> Changes() const { return {tiled_changes ? tiled_changes : change_slots.data(), change_count}; }
    DrawArgs draw;
    std::vector<StreamFetch> streams;
    std::span<const StreamFetch> Streams() const noexcept {
        if (actor_attributes) return {draw.streams, actor_attributes};
        return streams;
    }
    DrawPayload data;  // wholly overwritten indices/streams or GammaRamp, never borrowed bytes
    const CaptureArena* span_arena = nullptr;  // CPU ownership only; cleared before parent retirement
    std::shared_ptr<const CaptureArena> fence_arena;  // independent draws may retire in different render batches
    struct Shadow {
        struct Range {
            const uint8_t* source;
            size_t offset, bytes;
            uint32_t stream = UINT32_MAX, first = 0, stride = 0, attribute_offset = 0, format = 0, endian = 0;
            uint32_t fetch = UINT32_MAX, instruction = UINT32_MAX;
            bool anywhere = false, alias_anywhere = false;
        };
        std::vector<Range> ranges;
        size_t bytes = 0;
        uint64_t captured_fences = 0;
        uint64_t captured_presents = 0;
        uint32_t queued_signal = 0;  // last queued Signal value, not a live native writeback
    };
    std::unique_ptr<Shadow> shadow;  // sampled source leases only; rendering still uses data
    ResolveArgs resolve;
    CopyArgs copy;
    uint32_t flags = 0;
    float color[4] = {};
    float z = 1;
    uint32_t stencil = 0;
    Rect rect{};
    bool has_rect = false;
    uint32_t front[6] = {};
    uint32_t query = 0;
    union {
        uint64_t ended = 0;  // Poll: the EndQuery it asks about
        uint64_t issued;     // Present: producer timestamp for opt-in hitch diagnosis
    };
    uint32_t* where = nullptr;  // Signal
    uint32_t value = 0;
    std::function<void(Backend&, uint64_t)> job;
    std::vector<Rect> tiles;
    std::unique_ptr<CaptureArena> capture_arena;  // declared first: children/views die before their owner
    std::shared_ptr<TiledChanges> change_arena;
    std::vector<Child> tile_commands;
    std::unique_ptr<EarlyTile> early;

    void ReserveChild() {
        if (tile_commands.size() != tile_commands.capacity()) return;
        // Use the normal vector growth policy before Record advances the
        // bank mirror. A failed insertion must not swallow a material delta.
        tile_commands.emplace_back();
        tile_commands.pop_back();
    }
    void PrepareDraws() {
        if (!change_arena) return;
        auto& pool = *change_arena;
        pool.draw_count = 0;
        pool.available = {};
        try {
            if (!pool.draws) pool.draws = std::make_unique<Command[]>(TiledChanges::kDraws);
            if (!pool.indices) pool.indices = std::make_unique_for_overwrite<uint8_t[]>(TiledChanges::kIndexBytes);
            pool.available = {pool.indices.get(), TiledChanges::kIndexBytes};
        } catch (const std::bad_alloc&) { /* ordinary commands and payloads are still available */ }
    }
    Child NextDraw() {
        if (!change_arena || !change_arena->draws || change_arena->draw_count == TiledChanges::kDraws) return {};
        auto& c = change_arena->draws[change_arena->draw_count++];
        c.in_array = true;
        c.banks = 0;
        c.change_count = 0;
        return Child(&c);
    }
};

// Acquisition and retirement share queue_lock_. An outstanding parent keeps
// its own reference until all children have retired, even during early replay.
class TiledChangePool {
public:
    std::shared_ptr<TiledChanges> Acquire() noexcept {
        for (auto& arena : arenas_) {
            if (!arena) {
                try { arena = std::make_shared_for_overwrite<TiledChanges>(); }
                catch (const std::bad_alloc&) { return {}; }
            }
            if (arena.use_count() != 1) continue;
            arena->used = 0;
            return arena;
        }
        return {};  // keep recording to command vectors without waiting
    }
    size_t SpareBytes() const {
        size_t bytes = 0;
        for (const auto& arena : arenas_)
            if (arena.use_count() == 1) {
                bytes += sizeof(TiledChanges);
                if (arena->indices) bytes += TiledChanges::kIndexBytes;
                if (!arena->draws) continue;
                bytes += TiledChanges::kDraws * sizeof(Command);
                for (size_t i = 0; i < TiledChanges::kDraws; ++i) {
                    const auto& draw = arena->draws[i];
                    bytes += draw.streams.capacity() * sizeof(StreamFetch) +
                             draw.change_slots.capacity() * sizeof(Change);
                }
            }
        return bytes;
    }
private:
    std::array<std::shared_ptr<TiledChanges>, 3> arenas_;  // 19.125 MiB of slots total
};

// Active captured bytes, not the retained high-water size. The original layout
// concatenates indices and unique streams; segmented captures validate both owners.
size_t CapturedExtent(const Command& c) {
    size_t end = c.draw.indices ? size_t(c.draw.count) * (c.draw.index32 ? 4 : 2) : 0;
    const uintptr_t base = reinterpret_cast<uintptr_t>(c.data.data());
    if (c.actor_attributes && (!c.draw.streams || !c.draw.shared_indices || !c.streams.empty() ||
        !c.segmented || (c.actor_attributes != 4 && c.actor_attributes != 5))) return SIZE_MAX;
    if (c.segmented) {
        const auto streams = c.Streams();
        if (c.draw.fenced || !c.span_arena || streams.empty() || c.draw.streams != streams.data()) return SIZE_MAX;
        const uintptr_t indices = reinterpret_cast<uintptr_t>(c.draw.indices);
        if (c.draw.indices && (indices < base || indices - base > c.data.size() ||
                              end > c.data.size() - (indices - base))) return SIZE_MAX;
        for (size_t i = 0; i < streams.size(); ++i) {
            const auto& sf = streams[i];
            if (sf.size <= sf.first || !sf.data || !c.span_arena->Contains(sf.data, size_t(sf.size) - sf.first)) return SIZE_MAX;
            const size_t bytes = size_t(sf.size) - sf.first;
            bool duplicate = false;
            for (size_t j = 0; j < i; ++j)
                duplicate |= streams[j].data == sf.data && streams[j].size - streams[j].first == bytes;
            if (!duplicate) {
                if (bytes > SIZE_MAX - end) return SIZE_MAX;
                end += bytes;
            }
        }
        return end;  // logical active bytes, not one contiguous extent
    }
    for (const auto& sf : c.streams) {
        if (sf.size <= sf.first) continue;
        const uintptr_t at = reinterpret_cast<uintptr_t>(sf.data);
        const size_t bytes = sf.size - sf.first;
        if (at < base || at - base > c.data.size() || bytes > c.data.size() - (at - base)) return SIZE_MAX;
        end = std::max(end, size_t(at - base) + bytes);
    }
    return end <= c.data.size() ? end : SIZE_MAX;
}

constexpr size_t kTileShadowMaxBytes = 1024 * 1024;
constexpr size_t kTileShadowWindowBytes = 64 * 1024 * 1024;

bool CaptureTileShadow(const DrawArgs& source, Command& c) {
    if (c.segmented) return false;  // the opt-in path is disabled whenever source shadowing is requested
    const size_t bytes = CapturedExtent(c);
    if (!bytes || bytes > kTileShadowMaxBytes) return false;
    auto shadow = std::make_unique<Command::Shadow>();
    auto add = [&](Command::Shadow::Range range) {
        if (!range.bytes) return true;
        if (!range.source || range.bytes > UINTPTR_MAX - reinterpret_cast<uintptr_t>(range.source)) return false;
        for (const auto& kept : shadow->ranges)
            if (kept.offset == range.offset && kept.bytes == range.bytes) return true;
        shadow->ranges.push_back(range);
        shadow->bytes += range.bytes;
        return true;
    };
    Command::Shadow::Range indices{source.indices, 0, source.indices ? size_t(source.count) * (source.index32 ? 4 : 2) : 0};
    indices.stride = source.index32 ? 4 : 2;
    indices.endian = source.index_endian;
    if (!add(indices)) return false;
    for (size_t i = 0; i < c.streams.size(); ++i) {
        const auto& to = c.streams[i];
        if (to.size <= to.first) continue;
        if (!source.streams) return false;
        const auto& from = source.streams[i];
        if (!from.data || to.first < from.first || to.size > from.size) return false;
        const size_t shift = to.first - from.first;
        const uintptr_t address = reinterpret_cast<uintptr_t>(from.data);
        if (shift > UINTPTR_MAX - address) return false;
        Command::Shadow::Range range{
            reinterpret_cast<const uint8_t*>(address + shift),
            size_t(reinterpret_cast<uintptr_t>(to.data) - reinterpret_cast<uintptr_t>(c.data.data())), to.size - to.first};
        range.stream = uint32_t(i); range.first = to.first;
        range.stride = from.fetch.stride; range.attribute_offset = from.fetch.address;
        range.format = from.fetch.format; range.endian = from.endian;
        if (c.state.vs && c.state.vs->info.fetches.size() == c.streams.size()) {
            const auto& fetches = c.state.vs->info.fetches;
            range.fetch = fetches[i].fetch; range.instruction = fetches[i].address; range.anywhere = fetches[i].anywhere;
            for (size_t j = 0; j < fetches.size(); ++j)
                if (fetches[j].anywhere && source.streams[j].data == from.data) range.alias_anywhere = true;
        }
        if (!add(range)) return false;
    }
    if (shadow->bytes != bytes) return false;
    c.shadow = std::move(shadow);
    return true;
}

enum class ShadowResult { Match, Changed, Unreadable };
struct ShadowFailure { size_t range = 0, byte = 0; };
ShadowResult CompareTileShadow(const Command& c, ShadowFailure* failure = nullptr) {
#ifdef _WIN32
    // A broken title lease may include an unmapped source. Copy through the OS
    // rather than dereferencing it while testing that contract.
    static thread_local uint8_t scratch[64 * 1024];
    for (size_t index = 0; index < c.shadow->ranges.size(); ++index) {
        const auto& range = c.shadow->ranges[index];
        if (failure) *failure = {index, 0};
        if (range.offset > c.data.size() || range.bytes > c.data.size() - range.offset) return ShadowResult::Unreadable;
        for (size_t at = 0; at < range.bytes;) {
            if (failure) failure->byte = at;  // unreadable reports the attempted chunk's offset
            const size_t bytes = std::min(range.bytes - at, sizeof(scratch));
            SIZE_T read = 0;
            if (!ReadProcessMemory(GetCurrentProcess(), range.source + at, scratch, bytes, &read) || read != bytes)
                return ShadowResult::Unreadable;
            const uint8_t* owned = c.data.data() + range.offset + at;
            if (std::memcmp(scratch, owned, bytes)) {
                if (failure) failure->byte = at + size_t(std::mismatch(scratch, scratch + bytes, owned).first - scratch);
                return ShadowResult::Changed;
            }
            at += bytes;
        }
    }
    return ShadowResult::Match;
#else
    return ShadowResult::Unreadable;
#endif
}

// Log a guest address only when the entire range belongs to the 4 GiB guest window.
bool ShadowGuestAddress(const uint8_t* base, const uint8_t* source, size_t bytes, uint32_t& address) {
    const uintptr_t first = reinterpret_cast<uintptr_t>(base), at = reinterpret_cast<uintptr_t>(source);
    if (!base || at < first || at - first > UINT32_MAX || bytes > 0x100000000ull - (at - first)) return false;
    address = uint32_t(at - first);
    return true;
}

bool ReadsGuest(const Command& c) {
    if (c.op == Op::Draw) return c.draw.fenced || bool(c.shadow);
    if (c.op == Op::Job) return true;
    if (c.op == Op::TileReplay)
        for (const auto& child : c.tile_commands) if (ReadsGuest(*child)) return true;
    return false;
}

[[noreturn]] void ReplayError(const char* operation) {
    LOGE("Predicated tiling replay: unsupported %s; stopping", operation);
    logx::Flush();
    std::abort();
}

const char* OpName(Op op) {
    switch (op) {
        case Op::Draw: return "Draw";
        case Op::Clear: return "Clear";
        case Op::Resolve: return "Resolve";
        case Op::TileReplay: return "nested BeginTiling";
        case Op::EarlyTile: return "early upper tile";
        case Op::Copy: return "Copy";
        case Op::CpuRead: return "CPU readback latch";
        case Op::Present: return "Present";
        case Op::GammaRamp: return "SetGammaRamp";
        case Op::BeginQuery: return "BeginQuery";
        case Op::EndQuery: return "EndQuery";
        case Op::Poll: return "QueryResult";
        case Op::BeginQueryExtended: return "BeginQueryExtended";
        case Op::EndQueryExtended: return "EndQueryExtended";
        case Op::PollExtended: return "QueryResultExtended";
        case Op::Signal: return "Signal";
        case Op::Job: return "renderer job";
    }
    return "unknown operation";
}

const uint8_t* Bank(const State& s, uint32_t b) {
    const uint8_t* regs = reinterpret_cast<const uint8_t*>(s.regs);
    const uint8_t* from[kBankCount] = {regs, s.consts, s.bools, s.loops, s.fetch};
    return from[b];
}

// The XDK has eight 128-word register banks. Keep each bank's written prefix,
// including the registers a tile can change in a retained draw slot.
struct RegisterCoverage {
    static constexpr uint32_t kBankBytes = 128 * sizeof(uint32_t);
    std::array<uint8_t, kRegBytes / kBankBytes> blocks{};

    constexpr void Include(uint32_t offset) {
        auto& count = blocks[offset / kBankBytes];
        count = std::max(count, uint8_t((offset % kBankBytes) / kBlock + 1));
    }
};

constexpr RegisterCoverage TileRegisterCoverage() {
    RegisterCoverage coverage;
    for (uint32_t reg : {kPaScWindowOffset, kPaScWindowScissorTl, kPaScWindowScissorBr, kPaSuScModeCntl})
        coverage.Include((reg - kRegFirst) * sizeof(uint32_t));
    return coverage;
}

// the banks of a State in one place, as each side of the queue last saw them
class Banks {
public:
    // the title's side: s's blocks that differ from the last recorded, kept as the new last; of the float constants
    // and fetch constants only the blocks in consts (a bit each, vertex then pixel) and fetches, as the renderer reads
    // only what the shaders read
    void Record(const State& s, Command& c, const uint64_t (&consts)[4], const uint64_t (&fetches)[1]) {
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
        static const bool wide = IsProcessorFeaturePresent(PF_AVX2_INSTRUCTIONS_AVAILABLE) != 0;
        if (wide) return RecordWide(s, c, consts, fetches);
#endif
        RecordImpl<false>(s, c, consts, fetches);
    }
private:
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
    [[gnu::target("avx2"), gnu::noinline]]
    void RecordWide(const State& s, Command& c, const uint64_t (&consts)[4], const uint64_t (&fetches)[1]) {
        RecordImpl<true>(s, c, consts, fetches);
    }
#endif
    template<bool Wide>
    [[gnu::always_inline]] void RecordImpl(const State& s, Command& c, const uint64_t (&consts)[4], const uint64_t (&fetches)[1]) {
        size_t used = c.change_count;
        const bool dense = !used && s.consts && consts[0] == ~0ull && consts[1] == ~0ull && DenseVertex(s.consts, c);
        if (dense) used = kDenseSlots;
        uint32_t carried = 1u << kRegs;
        // recorded last, s left its unchanged blocks as they are here
        const uint64_t(&regs)[2] = &s == last_ ? s.changed_regs : s.kept_regs;
        last_ = &s;
        TakeBlocks<Wide>(Bank(s, kRegs), kBankAt[kRegs], regs, c, used);
        if (s.consts) {
            carried |= 1u << kConsts;
            const uint64_t masks[4] = {dense ? 0xffffull : consts[0], dense ? (~0ull << 32) : consts[1], consts[2], consts[3]};
            TakeBlocks<Wide>(s.consts, kBankAt[kConsts], masks, c, used);
        }
        if (s.bools) {
            static_assert(kBoolBytes == kBlock);
            carried |= 1u << kBools;
            Take<Wide>(s.bools, kBankAt[kBools], c, used);
        }
        if (s.loops) {
            carried |= 1u << kLoops;
            if (!state_equal::Fixed<kLoopBytes, Wide>(s.loops, bytes_ + kBankAt[kLoops]))
                for (uint32_t i = 0; i < kLoopBytes; i += kBlock) Take<Wide>(s.loops + i, kBankAt[kLoops] + i, c, used);
        }
        if (s.fetch) {
            carried |= 1u << kFetch;
            TakeBlocks<Wide>(s.fetch, kBankAt[kFetch], fetches, c, used);
        }
        // Write the active count and bank mask once per command, after any slot growth.
        c.change_count = uint16_t(used);
        c.banks = carried;
        c.state = s;
    }
public:
    void ApplyChanges(const Command& c, State& s) {
        // s is the state the command before left: of its registers only the changed blocks are copied
        uint8_t* regs = reinterpret_cast<uint8_t*>(s.regs);
        auto changes = c.Changes();
        if (!changes.empty() && changes.front().at == UINT16_MAX) {
            std::memcpy(bytes_ + kBankAt[kConsts] + kDenseOffset, std::as_bytes(changes).data() + kBlock, kDenseBytes);
            changes = changes.subspan(kDenseSlots);
        }
        for (const Change& ch : changes) {
            // Register reads use State::regs; only external banks need the render-side byte mirror.
            if (ch.at < sizeof(s.regs)) register_coverage_.Include(ch.at);
            uint8_t* to = ch.at < sizeof(s.regs) ? regs : bytes_;
            std::memcpy(to + ch.at, ch.bytes, kBlock);
        }
    }

    // Rebase the command's external bank pointers onto the render-side storage.
    void Apply(const Command& c, State& s) {
        ApplyChanges(c, s);
        static_cast<StateRest&>(s) = c.state;
        const uint8_t** to[kBankCount] = {nullptr, &s.consts, &s.bools, &s.loops, &s.fetch};
        for (uint32_t b = kConsts; b < kBankCount; b++) {
            bool carried = c.banks >> b & 1;
            *to[b] = carried ? bytes_ + kBankAt[b] : nullptr;
        }
    }

    const RegisterCoverage& Coverage() const { return register_coverage_; }

private:
    RegisterCoverage register_coverage_ = TileRegisterCoverage();
    // Slots 0..79 can carry the complete c32..191 snapshot after a 32-byte header.
    // These are exactly the bits excluded by the two dense masks in RecordImpl.
    static constexpr size_t kDenseOffset = 16 * kBlock;
    static constexpr size_t kDenseSlots = 80;
    static constexpr size_t kDenseBytes = kDenseSlots * kBlock;
    static_assert(std::is_trivially_copyable_v<Change> && kDenseSlots * sizeof(Change) >= kBlock + kDenseBytes);
    [[gnu::noinline]] bool DenseVertex(const uint8_t* from, Command& c) {
        if (!c.tiled_changes && c.change_slots.size() < kDenseSlots) return false;
        from += kDenseOffset;
        auto* last = bytes_ + kBankAt[kConsts] + kDenseOffset;
        // Sampling selects the encoding only. Copy the entire span, even when some blocks match.
        if (!std::memcmp(from, last, kBlock) || !std::memcmp(from + 512, last + 512, kBlock) ||
            !std::memcmp(from + 2048, last + 2048, kBlock)) return false;
        auto* slots = c.tiled_changes ? c.tiled_changes : c.change_slots.data();
        slots->at = UINT16_MAX;
        auto* snapshot = std::as_writable_bytes(std::span(slots, kDenseSlots)).data() + kBlock;
        std::memcpy(last, from, kDenseBytes);
        std::memcpy(snapshot, last, kDenseBytes);
        return true;
    }
    // the blocks of a bank with their bit set in mask
    template <bool Wide, size_t N>
    [[gnu::always_inline]] void TakeBlocks(const uint8_t* from, uint32_t bank_at, const uint64_t (&mask)[N], Command& c, size_t& used) {
        for (uint32_t w = 0; w < N; w++) {
            // a whole span read, as a relative read takes them, mostly matches: one compare first
            uint32_t span = w * 64 * kBlock;
            if (mask[w] == ~0ull && state_equal::Fixed<64 * kBlock, Wide>(from + span, bytes_ + bank_at + span)) continue;
            for (uint64_t m = mask[w]; m; m &= m - 1) {
                uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
                Take<Wide>(from + at, bank_at + at, c, used);
            }
        }
    }
    [[gnu::noinline, gnu::cold]] static void GrowChanges(Command& c, uint16_t offset, const uint8_t* last) {
        c.change_slots.emplace_back(offset, last);
    }
    // the block at in the banks, when it differs from the last recorded
    template<bool Wide>
    [[gnu::always_inline]] void Take(const uint8_t* from, uint32_t at, Command& c, size_t& used) {
        uint8_t* last = bytes_ + at;
        // Keep the same 32 bytes for the comparison and both writes. Guest data and slots may be unaligned.
        alignas(kBlock) uint8_t block[kBlock];
#if defined(PF_AVX2_INSTRUCTIONS_AVAILABLE) && defined(__clang__) && defined(__x86_64__)
        if constexpr (Wide) {
            using Vector = uint64_t __attribute__((vector_size(kBlock)));
            Vector current, previous;
            std::memcpy(&current, from, kBlock);
            std::memcpy(&previous, std::assume_aligned<kBlock>(last), kBlock);
            if (!__builtin_reduce_or(current ^ previous)) return;
            std::memcpy(block, &current, kBlock);
        } else
#endif
        {
            if (std::memcmp(from, last, kBlock) == 0) return;
            std::memcpy(block, from, kBlock);
        }
        std::memcpy(last, block, kBlock);
        // Commands may be larger than the current draw. Retain constructed slots and overwrite only the active prefix.
        if (c.tiled_changes) {
            c.tiled_changes[used++] = Change(uint16_t(at), block);
            return;
        }
        Change* slot = c.change_slots.data() + used;
        if (slot == c.change_slots.data() + c.change_slots.size()) [[unlikely]]
            GrowChanges(c, uint16_t(at), last);
        else
            *slot = Change(uint16_t(at), block);
        ++used;
    }

    alignas(64) uint8_t bytes_[kBankTotal] = {};
    const State* last_ = nullptr;  // the State recorded last
};

// the 32 byte blocks of mask, a bit each, from one bank into another
template <size_t N>
void CopyBlocks(const uint8_t* from, uint8_t* to, const uint64_t (&mask)[N]) {
    for (uint32_t w = 0; w < N; w++) {
        for (uint64_t m = mask[w]; m;) {
            uint32_t first = uint32_t(std::countr_zero(m));
            uint32_t run = uint32_t(std::countr_one(m >> first));
            uint32_t at = (w * 64 + first) * kBlock;
            // Inline the common one- and two-block constant reads without touching sparse gaps.
            if (run == 1) std::memcpy(to + at, from + at, kBlock);
            else if (run == 2) std::memcpy(to + at, from + at, 2 * kBlock);
            else std::memcpy(to + at, from + at, run * kBlock);
            m = first + run < 64 ? m & (~0ull << (first + run)) : 0;
        }
    }
}

// Lookup is valid for one queue walk. Each command keeps its immutable spans until its own workers finish.
struct FenceDrawCopies {
    CaptureSpanCache* cache;
    static constexpr uint64_t kMaxWorkCredit = 4ull << 30;
    uint64_t work_credit;
    std::shared_ptr<CaptureArena> arena;
    bool attempted = false;
    explicit FenceDrawCopies(CaptureSpanCache* spans, bool credit_hits = false)
        : cache(spans), work_credit(credit_hits ? kMaxWorkCredit : 0) {}
    FenceDrawCopies(const FenceDrawCopies&) = delete;
    ~FenceDrawCopies() { if (arena) cache->End(); }

    CaptureSpanCache* For(const Command& c, const ShaderInfo& vs) {
        if (!cache || !vs.fetch_anywhere || vs.unknown || vs.memexport || !c.draw.count ||
            vs.fetches.size() != c.streams.size() || c.streams.size() > CaptureSpanCache::kMaxStreams)
            return nullptr;
        // Small draws keep their reusable private storage. Target the large computed-index streams from the drive.
        bool large = false;
        for (size_t i = 0; i < c.streams.size(); ++i) {
            const auto& sf = c.streams[i];
            large |= vs.fetches[i].anywhere && sf.data && sf.size >= sf.first && sf.size - sf.first >= 64 * 1024;
        }
        if (!large) return nullptr;
        if (!attempted) {
            attempted = true;
            try { arena = std::make_shared<CaptureArena>(64 * 1024); }
            catch (const std::bad_alloc&) { return nullptr; }
            cache->Begin(*arena, false, 64u << 20, work_credit);
        }
        return arena ? cache : nullptr;
    }
};

// False means the ordinary private capture handled the complete draw.
bool Detach(Command& c, bool whole, const ShaderInfo* info = nullptr, DrawCopyDiagnostics* diagnostics = nullptr,
            FenceDrawCopies* release = nullptr, PayloadBlocks* blocks = nullptr) {
    static thread_local std::vector<StreamFetch> streams;
    streams = c.streams;
    DrawArgs a = c.draw;
    a.streams = streams.empty() ? nullptr : streams.data();
    a.fenced = false;
    const DrawArgs original = c.draw;
    CaptureSpanCache* spans = release && whole && info && !diagnostics ? release->For(c, *info) : nullptr;
    try {
        CopyDraw(a, streams.size(), whole, c, info, diagnostics, spans ? release->arena.get() : nullptr,
                 spans, spans ? &c.segmented : nullptr, false, blocks);
    } catch (...) {
        // CopyDraw updates its metadata before allocating. A retry must still
        // recognize this command's guest lease; storage growth is transactional.
        c.draw = original;
        std::copy(streams.begin(), streams.end(), c.streams.begin());
        throw;
    }
    if (c.segmented) {
        c.fence_arena = release->arena;
        c.span_arena = c.fence_arena.get();
    }
    c.draw.snapshot = c.seq;
    return spans != nullptr;
}

// a big endian fence stored at where, unless a later one is there already
void PassFence(uint32_t* where, uint32_t value) {
    std::atomic_ref<uint32_t> at(*where);
    uint32_t now = at.load(std::memory_order_relaxed);
    auto later = [&] { return int32_t(__builtin_bswap32(value) - __builtin_bswap32(now)) > 0; };
    while (later() && !at.compare_exchange_weak(now, value, std::memory_order_release)) {
    }
}

class ThreadedBackend final : public Backend {
public:
    ThreadedBackend(app::Renderer renderer, bool reuse_tiled_vertices, app::SelectVertexCapture select_vertex_capture)
        : renderer_(renderer), select_vertex_capture_(select_vertex_capture) {
        std::fill(std::begin(answered_), std::end(answered_), kNotEnded);
        std::fill(std::begin(polled_), std::end(polled_), kNotEnded);
        // Owned span comparisons and parent lifetimes are renderer-independent.
        const bool reuse = reuse_tiled_vertices;
        tile_shadow_ = enabled("XEX_TILING_BORROW_SHADOW");
        tile_borrow_ = !tile_shadow_ && enabled("XEX_TILING_BORROW");
        early_tile_ = renderer == app::Renderer::D3D12 && reuse && !tile_shadow_ && !tile_borrow_ && enabled("XEX_EARLY_TILE");
        capture_arena_enabled_ = enabled("XEX_CAPTURE_ARENA", reuse);
        tile_measure_ = tile_shadow_ || tile_borrow_ || enabled("XEX_CAPTURE_ARENA") || diag::Perf();
        tile_window_ = std::chrono::steady_clock::now();
        if (tile_shadow_ || tile_borrow_)
            LOGR("Tiled source experiment: %s; default remains owned; shadow samples every 1024th fenced draw, <=1 MiB, <=64 MiB checks/window",
                 tile_shadow_ ? "owned SHADOW (overrides borrowing)" : "BORROWED fenced sources");
        if (capture_arena_enabled_)
            LOGR("Tiled capture arena enabled: owned CPU bytes, 512 MiB inactive retention; allocation failure uses private payloads");
        const char* capture_diag = std::getenv("XEX_CAPTURE_DIAG");
        if (capture_diag && std::strcmp(capture_diag, "1") == 0) {
            capture_diagnostics_ = std::make_unique<DrawCopyDiagnostics>();
            try { capture_content_ = std::make_unique<CaptureContentProbe>(); }
            catch (const std::bad_alloc&) { LOGR("Parent content diagnostics unavailable: allocation failed"); }
            capture_window_ = std::chrono::steady_clock::now();
            LOGR("Capture diagnostics enabled: separate from FPS benchmarking; no captured bytes are reused");
            if (capture_content_)
                LOGR("Parent content diagnostics: one whole parent every 64, 8192 span + 8192 bundle entries, "
                     "256 MiB two-operand read-work cap per sampled parent; no data reuse or population estimate");
        }
        if (enabled("XEX_CAPTURE_SPAN_REUSE", reuse)) {
            if (!capture_arena_enabled_ || tile_borrow_ || tile_shadow_ || capture_diagnostics_) {
                LOGR("Owned span reuse unavailable: requires capture arena, owned sources, and detailed capture/shadow diagnostics off");
            } else {
                try { capture_spans_ = std::make_unique<CaptureSpanCache>(); }
                catch (const std::bad_alloc&) { LOGR("Owned span reuse unavailable: metadata allocation failed"); }
                if (capture_spans_)
                    LOGR("Owned span reuse enabled: exact source comparisons within one parent; fresh draw and index identities; 256 MiB comparison cap");
                const bool containment_probe = enabled("XEX_CAPTURE_CONTAINMENT_PROBE");
                if (capture_spans_ && containment_probe) {
                    if (capture_spans_->EnableContainmentProbe())
                        LOGR("Capture containment probe enabled: SHADOW only, one parent every 64, exact-cache misses >=4 KiB, "
                             "64 MiB two-operand cap per sampled parent; owned-byte comparisons, no capture policy change");
                    else LOGR("Capture containment probe unavailable: metadata allocation failed");
                }
                const char* containing = std::getenv("XEX_CAPTURE_CONTAINMENT_REUSE");
                const bool compare_containing = containing && std::strcmp(containing, "compare") == 0;
                if (capture_spans_ && !containment_probe && (compare_containing || enabled("XEX_CAPTURE_CONTAINMENT_REUSE", reuse))) {
                    if (capture_spans_->EnableContainmentReuse()) {
                        compare_containment_ = compare_containing;
                        reuse_containment_ = !compare_containing;
                        LOGR("Capture containment reuse: enabled=%u frame=0 compare=%u", unsigned(reuse_containment_),
                             unsigned(compare_containment_));
                    } else LOGR("Capture containment reuse unavailable: shadow enabled or metadata allocation failed");
                }
                share_vertex_uploads_ = capture_spans_ && enabled("XEX_PARENT_VERTEX_UPLOAD", reuse);
                if (share_vertex_uploads_) LOGR("Parent vertex upload reuse enabled for immutable segmented streams");
                const char* mode = std::getenv("XEX_PARENT_VERTEX_UPLOAD");
                compare_vertex_uploads_ = capture_spans_ && mode && std::strcmp(mode, "compare") == 0;
                if (compare_vertex_uploads_) LOGR("Parent vertex upload comparison: enabled=0 frame=0");
            }
        }
        const char* geometry_mode = std::getenv("XEX_GEOMETRY_TRIAL");
        if (geometry_mode && std::strcmp(geometry_mode, "compare") == 0) {
            compare_geometry_ = CaptureSpanCache::WideComparisonAvailable() && renderer == app::Renderer::D3D12;
            if (compare_geometry_) {
                geometry_trial.eligible_draws.store(0, std::memory_order_relaxed);
                geometry_trial.eligible_bytes.store(0, std::memory_order_relaxed);
                geometry_trial.mode.store(0, std::memory_order_relaxed);
                compare_span_bytes_ = true;
                LOGR("Geometry trial: ordinal=0 wide=0 tight_mesh=0 next_frame=1 previous_eligible_draws=0 previous_eligible_bytes=0");
            } else LOGR("Geometry trial unavailable: requires Windows D3D12 and AVX512F");
        } else if (const char* mode = std::getenv("XEX_SPAN_COMPARE")) {
            compare_span_bytes_ = std::strcmp(mode, "compare") == 0 && CaptureSpanCache::WideComparisonAvailable();
        }
#ifdef _WIN32
        if (capture_spans_ && renderer == app::Renderer::D3D12 && !tile_measure_ &&
            !compare_span_bytes_ && !compare_containment_ && enabled("XEX_GEOMETRY_COMPARE"))
            geometry_compare_.Arm();
        if (renderer == app::Renderer::D3D12 && capture_arena_enabled_ && enabled("XEX_PAYLOAD_BLOCKS", true)) {
            try { payload_blocks_ = std::make_unique<PayloadBlocks>(); }
            catch (const std::bad_alloc&) { LOGR("Renderer: keeping private draw allocations"); }
        }
#endif
    }
    ~ThreadedBackend() override {
        if (compare_geometry_) geometry_trial.mode.store(-1, std::memory_order_relaxed);
        if (capture_content_) capture_content_->Abort();
        if (capture_spans_) capture_spans_->End();
        {
            std::lock_guard lock(queue_lock_);
            stop_ = true;
        }
        ready_.notify_all();
        if (thread_.joinable()) thread_.join();
    }

    bool Init(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        LogSupport();
        if (!Start(renderer_) && !StartOther(renderer_)) return false;
        thread_ = std::thread([this] {
            kernel::UseHostCores();
            Run();
        });
        return true;
    }
    void Adopt(Shader& s, const std::string& hlsl) override { inner_->Adopt(s, hlsl); }

    void Draw(const State& s, const DrawArgs& a) override {
        if (!s.vs) return;
        auto c = tiling_capture_ ? tiling_capture_->NextDraw() : Command::Child{};
        if (!c) c = New(Op::Draw);
        const ShaderInfo& vs = inner_->Info(s.vs);
        uint64_t consts[4] = {vs.constants[0], vs.constants[1]};
        uint64_t fetches[1] = {s.vs->TextureFetchBlocks()};
        if (s.ps) {
            const ShaderInfo& ps = inner_->Info(s.ps);
            consts[2] = ps.constants[0];
            consts[3] = ps.constants[1];
            fetches[0] |= s.ps->TextureFetchBlocks();
        }
        auto* changes = tiling_capture_ ? tiling_capture_->change_arena.get() : nullptr;
        if (changes) c->tiled_changes = changes->Next();
        if (tiling_capture_) tiling_capture_->ReserveChild();
        recorded_banks_.Record(s, *c, consts, fetches);
        if (c->tiled_changes) changes->used += c->change_count;
        DrawArgs owned = a;
        if (tiling_capture_ && !tile_borrow_) owned.fenced = false;
        CaptureArena* arena = nullptr;
        if (capture_arena_enabled_ && tiling_capture_ && !owned.fenced) {
            if (!tiling_capture_->capture_arena) {
                try {
                    std::lock_guard lock(queue_lock_);
                    tiling_capture_->capture_arena = capture_arena_pool_.Acquire();
                    tiling_capture_->capture_arena->SetSource(inner_->MappedCaptures());
                } catch (const std::bad_alloc&) { /* retain the original private capture path */ }
            }
            arena = tiling_capture_->capture_arena.get();
        }
        const size_t allocations = arena ? arena->Allocations() : 0;
        const size_t arena_before = arena ? arena->Used() : 0;
        CaptureSpanCache* spans = nullptr;
        if (capture_spans_ && arena) {
            if (!capture_spans_->ActiveFor(arena)) capture_spans_->Begin(*arena, reuse_containment_);
            spans = capture_spans_.get();
        }
        CaptureSpanCache::ActorSlot* seed = nullptr;
        if (!share_actor_streams_ || !spans || !c->in_array || !ReuseActor(owned, vs, *c, *spans, seed)) {
            CopyDraw(owned, vs.fetches.size(), vs.fetch_anywhere, *c, &vs, capture_diagnostics_.get(), arena, spans,
                     &c->segmented, true, payload_blocks_.get(), changes ? &changes->available : nullptr);
        }
        c->span_arena = c->segmented ? arena : nullptr;
        if (tile_measure_ && capture_arena_enabled_ && tiling_capture_ && !owned.fenced) {
            if (c->data.IsSlice() || c->segmented) {
                ++arena_slices_;
            } else if (CapturedExtent(*c)) ++arena_fallbacks_;
            if (arena) arena_bytes_ += arena->Used() - arena_before;
            if (arena) arena_allocations_ += arena->Allocations() - allocations;
        }
        if (tiling_capture_ && a.fenced && tile_measure_) {
            ++tile_forced_;
            if (owned.fenced) ++tile_borrowed_;
            else {
                const size_t bytes = CapturedExtent(*c);
                if (bytes != SIZE_MAX) tile_owned_bytes_ += bytes;
                if (tile_shadow_ && (tile_shadow_sequence_++ % 1024) == 0) {
                    try {
                        if (!CaptureTileShadow(a, *c)) ++tile_shadow_skips_;
                        else {
                            c->shadow->captured_fences = fences_.load(std::memory_order_acquire);
                            c->shadow->captured_presents = tile_present_generation_.load(std::memory_order_relaxed);
                            c->shadow->queued_signal = __builtin_bswap32(signal_value_);
                        }
                    } catch (const std::bad_alloc&) {
                        ++tile_shadow_skips_;  // diagnostics cannot prevent the owned draw
                    }
                }
            }
        }
        // Observe only after ownership transfer succeeds. A failed CopyDraw or
        // child-vector insertion must not leave a diagnostic pointer to c.
        Command* captured = c.get();
        const bool pending_parent = bool(tiling_capture_);
        Push(std::move(c));
        if (seed) PublishActor(*spans, *seed, owned, *captured);
        if (capture_content_ && pending_parent) {
            if (capture_content_->Sampled())
                capture_content_->Observe(a, captured->draw, captured->streams.size(), captured->data.data(),
                                          CapturedExtent(*captured));
            else capture_content_->UnsampledDraw();
        }
    }
    void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
               const Rect* rect) override {
        std::unique_ptr<Command> c = New(Op::Clear);
        if (tiling_capture_) tiling_capture_->ReserveChild();
        recorded_banks_.Record(s, *c, kNoConstants, kNoFetches);
        c->flags = flags;
        std::memcpy(c->color, color, sizeof(c->color));
        c->z = z;
        c->stencil = stencil;
        c->has_rect = rect != nullptr;
        if (rect) c->rect = *rect;
        Push(std::move(c));
    }
    void Resolve(const State& s, const ResolveArgs& r) override {
        std::unique_ptr<Command> c = New(Op::Resolve);
        if (tiling_capture_) tiling_capture_->ReserveChild();
        recorded_banks_.Record(s, *c, kNoConstants, kNoFetches);
        c->resolve = r;
        Push(std::move(c));
    }
    bool BeginTilingReplay(std::span<const Rect> tiles) override {
        if (tiling_capture_) ReplayError("nested BeginTiling");
        if (!ValidReplayTiles(tiles)) return false;
        {
            std::lock_guard lock(queue_lock_);
            for (bool open : open_) if (open) ReplayError("query spanning BeginTiling");
            for (const auto& [id, q] : extended_)
                if (q.open) ReplayError("extended query spanning BeginTiling");
        }
        Flush();
        tiling_capture_ = New(Op::TileReplay);
        tiling_capture_->PrepareDraws();
        tiling_capture_->tiles.assign(tiles.begin(), tiles.end());
        share_actor_streams_ = capture_spans_ && capture_spans_->StaticMeshesActive() &&
            renderer_ == app::Renderer::D3D12 && !OfferEarlyTile() && !capture_content_ &&
            !tile_borrow_ && !tile_shadow_ && !capture_diagnostics_;
        if (capture_content_) capture_content_->Begin();
        if (capture_spans_) capture_spans_->End();  // the next successful arena acquisition begins a fresh lookup generation
        return true;
    }
    void EndTilingReplay() override {
        if (!tiling_capture_) ReplayError("EndTiling without BeginTiling");
        share_actor_streams_ = false;
        if (capture_content_) capture_content_->End();  // invalidate before a renderer may retire/rewind the parent
        if (capture_spans_) capture_spans_->End();
        if (tiling_capture_->early) tiling_capture_->early->sealed = EarlyTile::Clock::now();
        Push(std::move(tiling_capture_));
    }
    void Copy(const CopyArgs& a) override {
        std::unique_ptr<Command> c = New(IsCpuRead(a) ? Op::CpuRead : Op::Copy);
        c->copy = a;
        Push(std::move(c));
    }
    void Present(const uint32_t front[6]) override {
        if (tile_shadow_) tile_present_generation_.fetch_add(1, std::memory_order_relaxed);
        if (capture_diagnostics_) ReportCaptures();
        if (tile_measure_) ReportTileReads();
        if (compare_containment_ && ++containment_frames_ % 600 == 0) {
            reuse_containment_ = !reuse_containment_;
            LOGR("Capture containment reuse: enabled=%u frame=%llu compare=1", unsigned(reuse_containment_),
                 (unsigned long long)containment_frames_);
        }
        std::unique_ptr<Command> c = New(Op::Present);
        if (capture_spans_) {
            if (auto* source = inner_->MappedCaptures()) source->PublishMeshes(capture_spans_->StaticMeshesActive());
        }
        std::memcpy(c->front, front, sizeof(c->front));
        if (hitch::enabled) c->issued = hitch::Start();
        Push(std::move(c));
        {
            std::unique_lock lock(queue_lock_);
            queued_presents_++;
            const bool measure = diag::Perf();
            const auto began = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            hitch::Timer timer{hitch::GuestQueue};
            presented_.wait(lock, [&] { return presents_ + 1 >= queued_presents_; });
            if (measure) diag::present_queue.Add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - began).count()));
        }
        if (inner_->Lost()) {
            Recover();
        } else {
            // A busy settings UI can defer a switch one frame. Never hold its
            // lock while draining the render worker, which draws the UI.
            std::unique_lock lock(app::UiLock(), std::try_to_lock);
            if (lock) {
                const auto want = Renderer(app::Get().renderer);
                lock.unlock();
                if (want != renderer_) Swap(want);
            }
        }
#ifdef _WIN32
        if (capture_spans_) {
            const auto* source = inner_->MappedCaptures();
            geometry_compare_.Present(*capture_spans_, renderer_ == app::Renderer::D3D12 || portable_watch_,
                                      source && source->map_city_streams);
        }
#endif
        if (compare_span_bytes_) {
            const auto now = std::chrono::steady_clock::now();
            if (++span_compare_frames_ == 1) span_compare_since_ = now;
            if (now - span_compare_since_ >= std::chrono::seconds(4)) {
                span_compare_since_ = now;
                ++span_compare_ordinal_;
                if (compare_geometry_) {
                    // Traverse each single-factor transition in both directions.
                    constexpr int modes[] = {0, 1, 3, 2, 0, 2, 3, 1};
                    const int mode = modes[span_compare_ordinal_ % std::size(modes)];
                    wide_span_bytes_ = (mode & 1) != 0;
                    geometry_trial.mode.store(mode, std::memory_order_relaxed);
                    LOGR("Geometry trial: ordinal=%llu wide=%u tight_mesh=%u next_frame=%llu previous_eligible_draws=%llu previous_eligible_bytes=%llu",
                         (unsigned long long)span_compare_ordinal_, unsigned(wide_span_bytes_), unsigned((mode & 2) != 0),
                         (unsigned long long)(span_compare_frames_ + 1),
                         (unsigned long long)geometry_trial.eligible_draws.exchange(0, std::memory_order_relaxed),
                         (unsigned long long)geometry_trial.eligible_bytes.exchange(0, std::memory_order_relaxed));
                } else {
                    wide_span_bytes_ = !wide_span_bytes_;
                    LOGR("Capture span equality: wide=%u ordinal=%llu next_frame=%llu compare=1 available=1",
                         unsigned(wide_span_bytes_), (unsigned long long)span_compare_ordinal_,
                         (unsigned long long)(span_compare_frames_ + 1));
                }
                if (capture_spans_) capture_spans_->SetWideComparison(wide_span_bytes_);
                if (fence_spans_) fence_spans_->SetWideComparison(wide_span_bytes_);
            }
        }
    }
    void SetGammaRamp(const GammaRamp& ramp) override {
        auto c = New(Op::GammaRamp);
        c->data.EnsureForOverwrite(sizeof(ramp));
        std::memcpy(c->data.data(), &ramp, sizeof(ramp));
        Push(std::move(c));
    }
    void BeginQuery(uint32_t query) override {
        {
            std::lock_guard lock(queue_lock_);
            uint32_t slot = query % kQuerySlots;
            ended_[slot] = kNotEnded;
            open_[slot] = true;
            queries_[slot] = query;
            carried_[slot] = 0;
        }
        std::unique_ptr<Command> c = New(Op::BeginQuery);
        c->query = query;
        Push(std::move(c));
    }
    void EndQuery(uint32_t query) override {
        std::unique_ptr<Command> c = New(Op::EndQuery);
        c->query = query;
        uint64_t seq = Push(std::move(c));
        std::lock_guard lock(queue_lock_);
        ended_[query % kQuerySlots] = seq;
        open_[query % kQuerySlots] = false;
    }
    // pending until the render thread answered a poll of the ended query, which the title queues and never waits on
    bool QueryResult(uint32_t query, uint32_t& samples) override {
        if (tiling_capture_) ReplayError("QueryResult");
        uint32_t slot = query % kQuerySlots;
        uint64_t ended;
        {
            std::lock_guard lock(queue_lock_);
            ended = ended_[slot];
            if (ended > ran_) return false;
            if (answered_[slot] == ended) {
                samples = answers_[slot];
                return true;
            }
            if (polled_[slot] == ended) return false;
            polled_[slot] = ended;
        }
        std::unique_ptr<Command> c = New(Op::Poll);
        c->query = query;
        c->ended = ended;
        Push(std::move(c));
        return false;
    }
    void BeginQueryExtended(uint32_t query) override {
        {
            std::lock_guard lock(queue_lock_);
            extended_[query] = {};
            extended_[query].open = true;
            extended_[query].ended = kNotEnded;
        }
        auto c = New(Op::BeginQueryExtended);
        c->query = query;
        Push(std::move(c));
    }
    void EndQueryExtended(uint32_t query) override {
        auto c = New(Op::EndQueryExtended);
        c->query = query;
        uint64_t seq = Push(std::move(c));
        std::lock_guard lock(queue_lock_);
        auto it = extended_.find(query);
        if (it == extended_.end()) return;
        it->second.ended = seq;
        it->second.open = false;
    }
    QueryStatus QueryResultExtended(uint32_t query, QueryCounts& counts) override {
        if (tiling_capture_) ReplayError("QueryResultExtended");
        uint64_t ended;
        {
            std::lock_guard lock(queue_lock_);
            auto it = extended_.find(query);
            if (it == extended_.end()) return QueryStatus::Failed;
            auto& q = it->second;
            ended = q.ended;
            if (!ended || ended == kNotEnded || ended > ran_) return QueryStatus::Pending;
            if (q.answered == ended) {
                if (q.status == QueryStatus::Ready) counts = q.answer;
                return q.status;
            }
            if (q.polled == ended) return QueryStatus::Pending;
            q.polled = ended;
        }
        auto c = New(Op::PollExtended);
        c->query = query;
        c->ended = ended;
        Push(std::move(c));
        return QueryStatus::Pending;
    }
    void Signal(uint32_t* where, uint32_t value) override {
        std::unique_ptr<Command> c = New(Op::Signal);
        c->where = where;
        c->value = value;
        {
            std::lock_guard lock(queue_lock_);
            signal_where_ = where;
            signal_value_ = value;
        }
        Push(std::move(c));
    }
    void Run(std::function<void(Backend&, uint64_t)> job) override {
        std::unique_ptr<Command> c = New(Op::Job);
        c->job = std::move(job);
        Push(std::move(c));
    }
    // A large backlog can take longer to copy under queue_lock_ than to render.
    // Give the worker a bounded chance to consume it while the title still owns
    // the fence. Never infer completion from a timeout or from the signal value.
    void GiveDrawsTimeToRun(std::unique_lock<std::mutex>& lock) {
        if (!drain_fence_draws_ || queue_.size() < kBatchDraws) return;
        size_t count = 0;
        uint64_t last = 0;
        for (const auto& c : queue_) {
            if (c->op == Op::Draw && c->draw.fenced) {
                ++count;
                last = c->seq;
            }
        }
        if (count < kBatchDraws) return;
        hitch::Timer wait{hitch::WaitReaders};
        const auto start = std::chrono::steady_clock::now();
        const auto until = start + std::chrono::microseconds(2 * std::min<size_t>(count, 2000));
        lock.unlock();
        while (ran_.load(std::memory_order_acquire) < last && std::chrono::steady_clock::now() < until)
            std::this_thread::yield();
        lock.lock();
        if (diag::Perf()) {
            ++drain_calls_;
            drain_draws_ += count;
            drain_ns_ += std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - start).count();
        }
    }

    // Detach every remaining queued source and wait for running readers and jobs.
    void PassSignals() override {
        if (tiling_capture_) ReplayError("PassSignals fence wait");
        uint32_t* where;
        uint32_t value;
        uint64_t reading;
        Flush();
        {
            std::unique_lock lock(queue_lock_);
            if (!signal_where_) return;
            GiveDrawsTimeToRun(lock);
            FenceDrawCopies release(reuse_fence_spans_ ? fence_spans_.get() : nullptr, credit_fence_hits_);
            const bool measure = diag::Perf();
            const auto before = measure ? DetachCounts() : DetachProgress{};
            const auto began = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            uint64_t job = 0;
            hitch::Timer copies{hitch::Detach};
            for (std::unique_ptr<Command>& c : queue_) {
                ReleaseQueuedSources(*c, release);
                if (c->op == Op::Job) job = c->seq;
            }
            if (measure && tile_detached_ != before.draws) {
                const auto elapsed = std::chrono::steady_clock::now() - began;
                const auto ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count());
                const auto after = DetachCounts();
                const uint64_t draws = after.draws - before.draws;
                ++walks_.count;
                walks_.max_draws = std::max(walks_.max_draws, draws);
                if (walks_.count == 1 || ns > walks_.longest_ns) {
                    walks_.longest_ns = ns;
                    walks_.longest = {draws, after.logical - before.logical, after.written - before.written,
                                      after.unknown - before.unknown};
                }
            }
            where = signal_where_;
            value = signal_value_;
            reading = std::max(reading_, job);
        }
        // the running batch ends sooner than a sleep and its wake would
        hitch::Timer wait{hitch::WaitReaders};
        for (uint32_t spins = 0; ran_.load(std::memory_order_acquire) < reading; spins++) {
            if (spins < kSpins) {
                _mm_pause();
            } else {
                std::this_thread::yield();
            }
        }
        fences_.fetch_add(1, std::memory_order_release);
        PassFence(where, value);
    }

private:
    struct DetachProgress { uint64_t draws = 0, logical = 0, written = 0, unknown = 0; };
    DetachProgress DetachCounts() const {
        return {tile_detached_, detach_bytes_, detach_uncached_bytes_ + (fence_spans_ ? fence_spans_->totals.copied_bytes : 0),
                detach_unknown_};
    }

    void CheckTileShadow(Command& c, int tile) {
        if (!c.shadow) return;
        const size_t bytes = c.shadow->bytes;
        size_t remaining = tile_shadow_budget_.load(std::memory_order_relaxed);
        while (remaining >= bytes && !tile_shadow_budget_.compare_exchange_weak(
                   remaining, remaining - bytes, std::memory_order_relaxed)) {}
        if (remaining < bytes) { ++tile_shadow_skips_; return; }
        ++tile_shadow_checks_;
        tile_shadow_bytes_.fetch_add(bytes, std::memory_order_relaxed);
        ShadowFailure failure;
        const ShadowResult result = CompareTileShadow(c, &failure);
        if (result == ShadowResult::Match) return;
        if (result == ShadowResult::Changed) ++tile_shadow_changed_;
        else ++tile_shadow_unreadable_;
        if (tile_shadow_errors_.fetch_add(1, std::memory_order_relaxed) < 16) {
            const auto& range = c.shadow->ranges[failure.range];
            uint32_t address = 0;
            const bool guest = ShadowGuestAddress(mem::Base(), range.source, range.bytes, address);
            const Shader* vs = c.state.vs;
            LOGR("Tiled source shadow %s: draw %llu, %zu active bytes; phase=%s tile=%d range=%zu kind=%s stream=%u "
                 "guest=%u:%08X bytes=%zu changed_offset=%zu first=%u stride=%u attribute_offset=%u format=%08X endian=%u fetch=%u instruction=%u "
                 "anywhere=fetch:%u/alias:%u/shader:%u unknown=%u memexport=%u vs=%016llX ps=%016llX "
                 "host_fences=%llu/%llu last_queued_signal=%08X producer_presents=%llu/%llu; owned rendering preserved (no source bytes logged)",
                 result == ShadowResult::Changed ? "MISMATCH" : "UNREADABLE", (unsigned long long)c.seq, bytes,
                 tile < 0 ? "queued-release" : "tile", tile, failure.range,
                 range.stream == UINT32_MAX ? "index" : "stream", range.stream,
                 unsigned(guest), address, range.bytes, failure.byte, range.first, range.stride, range.attribute_offset, range.format, range.endian,
                 range.fetch, range.instruction, unsigned(range.anywhere), unsigned(range.alias_anywhere),
                 unsigned(vs && vs->info.fetch_anywhere), vs ? vs->info.unknown : 0, unsigned(vs && vs->info.memexport),
                 (unsigned long long)(vs ? vs->hash : 0), (unsigned long long)(c.state.ps ? c.state.ps->hash : 0),
                 (unsigned long long)c.shadow->captured_fences, (unsigned long long)fences_.load(std::memory_order_acquire),
                 c.shadow->queued_signal, (unsigned long long)c.shadow->captured_presents,
                 (unsigned long long)tile_present_generation_.load(std::memory_order_relaxed));
        }
    }

    // queue_lock_ keeps these commands out of Take until every guest reference
    // is detached or checked and discarded. Allocation failure leaves the fence unpassed.
    void ReleaseQueuedSources(Command& c, FenceDrawCopies& release) {
        if (c.op == Op::Draw) {
            if (c.draw.fenced) {
                const bool measure = diag::Perf();
                std::chrono::steady_clock::time_point start;
                if (measure) start = std::chrono::steady_clock::now();
                const bool attempted = Detach(c, c.state.vs->info.fetch_anywhere, &c.state.vs->info,
                                              capture_diagnostics_.get(), &release, payload_blocks_.get());
                if (measure) {
                    const auto duration = std::chrono::steady_clock::now() - start;
                    const uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
                    detach_ns_ += ns;
                    detach_max_ns_ = std::max(detach_max_ns_, ns);
                    if (c.draw.refined_stream_original_bytes) {
                        ++detach_refined_draws_;
                        detach_refined_original_ += c.draw.refined_stream_original_bytes;
                        detach_refined_actual_ += c.draw.refined_stream_bounded_bytes;
                    }
                    // The private capture packs indices and each unique stream consecutively.
                    // Its retained allocation may exceed the bytes overwritten by this draw.
                    const size_t bytes = CapturedExtent(c);
                    if (bytes == SIZE_MAX) ++detach_unknown_;
                    else {
                        detach_bytes_ += bytes;
                        detach_max_bytes_ = std::max<uint64_t>(detach_max_bytes_, bytes);
                        if (reuse_fence_spans_ && !c.segmented && bytes > detach_largest_fallback_) {
                            detach_largest_fallback_ = bytes;
                            detach_fallback_shader_ = c.state.vs->hash;
                            detach_fallback_attempted_ = attempted;
                        }
                        // Span cache counts every vertex write it attempts, even if that draw later falls back.
                        if (!attempted) detach_uncached_bytes_ += bytes;
                        else if (c.draw.indices) detach_uncached_bytes_ += uint64_t(c.draw.count) * (c.draw.index32 ? 4 : 2);
                    }
                }
                if (tile_measure_) ++tile_detached_;
            }
            CheckTileShadow(c, -1);
            c.shadow.reset();
        } else if (c.op == Op::TileReplay) {
            for (auto& child : c.tile_commands) ReleaseQueuedSources(*child, release);
        }
    }

    void ReportTileReads() {
        ++tile_frames_;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - tile_window_).count();
        if (seconds < 1.0) return;
        if (capture_arena_enabled_) {
            size_t retained, count, active_capacity, active_bytes, active_count;
            {
                std::lock_guard lock(queue_lock_);
                retained = capture_arena_pool_.Capacity();
                count = capture_arena_pool_.Count();
                active_capacity = arena_active_capacity_;
                active_bytes = arena_active_bytes_;
                active_count = arena_active_count_;
            }
            LOGR("capture arena %.3fs/%llu frames: slices %llu, copied %.3f MiB, new blocks %llu, private fallbacks %llu; "
                 "active parents %zu used/capacity %.3f/%.3f MiB; inactive arenas %zu capacity %.3f MiB (512 MiB cap)",
                 seconds, (unsigned long long)tile_frames_, (unsigned long long)std::exchange(arena_slices_, 0),
                 std::exchange(arena_bytes_, 0) / (1024.0 * 1024.0),
                 (unsigned long long)std::exchange(arena_allocations_, 0), (unsigned long long)std::exchange(arena_fallbacks_, 0),
                 active_count, active_bytes / (1024.0 * 1024.0), active_capacity / (1024.0 * 1024.0),
                 count, retained / (1024.0 * 1024.0));
        }
        if (capture_spans_) {
            const auto& t = capture_spans_->totals;
            LOGR("capture span reuse %.3fs/%llu frames: segmented draws %llu; hits/misses/different/budget/fallbacks %llu/%llu/%llu/%llu/%llu; "
                 "vertex copied/reused %.3f/%.3f MiB; logical two-operand work %.3f MiB (includes certified skips; indices separate)",
                 seconds, (unsigned long long)tile_frames_, (unsigned long long)t.segmented_draws,
                 (unsigned long long)t.hits, (unsigned long long)t.misses, (unsigned long long)t.differences,
                 (unsigned long long)t.budget_skips, (unsigned long long)t.fallbacks,
                 t.copied_bytes / (1024.0 * 1024.0), t.reused_bytes / (1024.0 * 1024.0),
                 t.work_bytes / (1024.0 * 1024.0));
            if (const auto* p = capture_spans_->ContainmentStats(); p && capture_spans_->HasContainmentReuse()) {
                LOGR("capture containment reuse window: active/begun parents %llu/%llu, checked equal %llu %.3f MiB; "
                     "different %llu; two-operand work %.3f MiB; capped %llu %.3f MiB",
                     (unsigned long long)p->sampled, (unsigned long long)p->parents,
                     (unsigned long long)p->equal, p->equal_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->different, p->work_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->budget_skips, p->budget_bytes / (1024.0 * 1024.0));
            } else if (p)
                LOGR("capture containment shadow %.3fs/%llu frames: parents begun/sampled/ended %llu/%llu/%llu; "
                     "sampled exact-miss copied spans/bytes %llu/%.3f MiB, below4KiB %llu/%.3f MiB; "
                     "strict containing candidates/bytes %llu/%.3f MiB, equal %llu/%.3f MiB, different %llu; "
                     "two-operand work %.3f MiB, budget skips/bytes %llu/%.3f MiB, evictions %llu "
                     "(sampled policy-specific observations; no global savings estimate)",
                     seconds, (unsigned long long)tile_frames_, (unsigned long long)p->parents,
                     (unsigned long long)p->sampled, (unsigned long long)p->ended,
                     (unsigned long long)p->miss_copies, p->miss_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->small_copies, p->small_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->candidates, p->candidate_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->equal, p->equal_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->different, p->work_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->budget_skips, p->budget_bytes / (1024.0 * 1024.0),
                     (unsigned long long)p->evictions);
            capture_spans_->ResetWindow();
        }
        if (diag::Perf()) {
            LOGR("queued fenced detach %.3fs/%llu frames: %llu draws, %llu payload bytes, %llu largest bytes, "
                 "%llu unknown extents; %.3f ms total, %.3f ms longest",
                 seconds, (unsigned long long)tile_frames_, (unsigned long long)tile_detached_,
                 (unsigned long long)std::exchange(detach_bytes_, 0), (unsigned long long)std::exchange(detach_max_bytes_, 0),
                 (unsigned long long)std::exchange(detach_unknown_, 0), std::exchange(detach_ns_, 0) / 1e6,
                 std::exchange(detach_max_ns_, 0) / 1e6);
            if (fence_spans_) {
                const auto& t = fence_spans_->totals;
                LOGR("fence vertex reuse: %llu written bytes including indices, %llu reused vertex bytes, "
                     "%llu comparison work bytes, %llu segmented draws, %llu fallback draws, %llu differing spans",
                     (unsigned long long)(detach_uncached_bytes_ + t.copied_bytes), (unsigned long long)t.reused_bytes,
                     (unsigned long long)t.work_bytes, (unsigned long long)t.segmented_draws,
                     (unsigned long long)t.fallbacks, (unsigned long long)t.differences);
                if (tile_detached_ || detach_largest_fallback_ || t.segmented_draws || t.fallbacks)
                    LOGR("fence span limits: comparison denied %llu spans/%llu bytes, arena denied %llu spans/%llu bytes, "
                         "credited %llu comparison-work bytes; largest nonsegmented draw %llu bytes vs=%016llx attempted=%u",
                         (unsigned long long)t.budget_skips, (unsigned long long)t.budget_denied_bytes,
                         (unsigned long long)t.arena_denials, (unsigned long long)t.arena_denied_bytes,
                         (unsigned long long)t.credited_work_bytes, (unsigned long long)detach_largest_fallback_,
                         (unsigned long long)detach_fallback_shader_, unsigned(detach_fallback_attempted_));
                detach_largest_fallback_ = detach_fallback_shader_ = 0;
                detach_fallback_attempted_ = false;
                fence_spans_->ResetWindow();
            }
            if (detach_refined_draws_)
                LOGR("fence refined geometry: %llu detached draws, %llu original / %llu required unique stream bytes",
                     (unsigned long long)std::exchange(detach_refined_draws_, 0),
                     (unsigned long long)std::exchange(detach_refined_original_, 0),
                     (unsigned long long)std::exchange(detach_refined_actual_, 0));
            if (drain_calls_) {
                LOGR("fence backlog: %llu releases, %llu queued draws before wait, %.3f ms total wait",
                     (unsigned long long)std::exchange(drain_calls_, 0), (unsigned long long)std::exchange(drain_draws_, 0),
                     std::exchange(drain_ns_, 0) / 1e6);
            }
            if (walks_.count) {
                const auto w = std::exchange(walks_, {});
                LOGR("fence release walks: %llu nonempty, %llu maximum draws; longest %.3f ms for %llu draws, "
                     "%llu logical bytes, %llu written bytes, %llu unknown extents (queue scan and detach, excludes running-reader wait)",
                     (unsigned long long)w.count, (unsigned long long)w.max_draws, w.longest_ns / 1e6,
                     (unsigned long long)w.longest.draws, (unsigned long long)w.longest.logical,
                     (unsigned long long)w.longest.written, (unsigned long long)w.longest.unknown);
            }
            detach_uncached_bytes_ = 0;
        }
        LOGR("tiled source %.3fs/%llu frames: incoming fenced %llu, borrowed %llu, detached queued %llu; "
             "owned active %.3f MiB (borrowed byte savings not measured); shadow checks %llu, requested %.3f MiB, "
             "changed/unreadable/skipped %llu/%llu/%llu",
             seconds, (unsigned long long)tile_frames_, (unsigned long long)std::exchange(tile_forced_, 0),
             (unsigned long long)std::exchange(tile_borrowed_, 0), (unsigned long long)std::exchange(tile_detached_, 0),
             std::exchange(tile_owned_bytes_, 0) / (1024.0 * 1024.0),
             (unsigned long long)tile_shadow_checks_.exchange(0), tile_shadow_bytes_.exchange(0) / (1024.0 * 1024.0),
             (unsigned long long)tile_shadow_changed_.exchange(0), (unsigned long long)tile_shadow_unreadable_.exchange(0),
             (unsigned long long)tile_shadow_skips_.exchange(0));
        tile_shadow_budget_.store(kTileShadowWindowBytes, std::memory_order_relaxed);
        tile_frames_ = 0;
        tile_window_ = now;
    }

    struct PoolCapacity {
        uint64_t count = 0, bytes = 0, capacity = 0, maximum = 0, auxiliary = 0;
    };
    static PoolCapacity Capacity(const std::vector<std::unique_ptr<Command>>& pool) {
        PoolCapacity result;
        for (const auto& c : pool) {
            if (!c) continue;
            ++result.count;
            result.bytes += c->data.size();
            result.capacity += c->data.PrivateCapacity();
            result.maximum = std::max<uint64_t>(result.maximum, c->data.PrivateCapacity());
            result.auxiliary += c->change_slots.capacity() * sizeof(Change) + c->streams.capacity() * sizeof(StreamFetch) +
                                c->tiles.capacity() * sizeof(Rect) + c->tile_commands.capacity() * sizeof(std::unique_ptr<Command>);
            if (c->shadow) result.auxiliary += sizeof(Command::Shadow) + c->shadow->ranges.capacity() * sizeof(Command::Shadow::Range);
        }
        return result;
    }

    // d3d9 serializes producer calls. The render thread only touches free_,
    // inspected here under its queue lock; active commands are deliberately excluded.
    void ReportCaptures() {
        ++capture_frames_;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - capture_window_).count();
        if (seconds < 1.0) return;
        PoolCapacity spare, freed;
        uint64_t trimmed_payloads, trimmed_bytes;
        {
            std::lock_guard lock(queue_lock_);
            spare = Capacity(spare_);
            freed = Capacity(free_);
            for (const auto& list : free_tile_lists_) freed.auxiliary += list.capacity() * sizeof(std::unique_ptr<Command>);
            freed.auxiliary += change_pool_.SpareBytes();
            trimmed_payloads = std::exchange(capture_trimmed_payloads_, 0);
            trimmed_bytes = std::exchange(capture_trimmed_bytes_, 0);
        }
        constexpr double mb = 1024.0 * 1024.0;
        const auto& t = capture_diagnostics_->totals;
        LOGR("capture diag %.3fs/%llu frames: calls %llu borrowed %llu; index/stream/narrowed %.3f/%.3f/%.3f MiB "
             "(per frame %.3f/%.3f/%.3f MiB), unique ranges %llu",
             seconds, (unsigned long long)capture_frames_, (unsigned long long)t.captures, (unsigned long long)t.borrowed,
             t.indices / mb, t.streams / mb, t.narrowed / mb, t.indices / mb / capture_frames_,
             t.streams / mb / capture_frames_, t.narrowed / mb / capture_frames_, (unsigned long long)t.ranges);
        LOGR("capture diag bounded range evidence (no reuse): probes/matches/mutations/misses/evictions %llu/%llu/%llu/%llu/%llu; "
             "matched/work/retained %.3f/%.3f/%.3f MiB; oversized/budget/allocation skips %llu/%llu/%llu",
             (unsigned long long)t.probes, (unsigned long long)t.matches, (unsigned long long)t.mutations,
             (unsigned long long)t.misses, (unsigned long long)t.evictions, t.matched_bytes / mb, t.work_bytes / mb,
             capture_diagnostics_->RetainedBytes() / mb, (unsigned long long)t.oversized,
             (unsigned long long)t.budget_skips, (unsigned long long)t.allocation_failures);
        LOGR("capture diag INACTIVE pools only (counts,data size/capacity/max,auxiliary MiB): "
             "spare %llu,%.3f/%.3f/%.3f,%.3f; free %llu,%.3f/%.3f/%.3f,%.3f; excludes active/pending/replay and allocator overhead",
             (unsigned long long)spare.count, spare.bytes / mb, spare.capacity / mb, spare.maximum / mb, spare.auxiliary / mb,
             (unsigned long long)freed.count, freed.bytes / mb, freed.capacity / mb, freed.maximum / mb, freed.auxiliary / mb);
        LOGR("capture diag payload churn: successful resizes/reallocations %llu/%llu; initialized/relocated logical %.3f/%.3f MiB; "
             "retired trimmed payloads %llu, capacity %.3f MiB (window totals, not measured CPU cost)",
             (unsigned long long)t.resizes, (unsigned long long)t.reallocations, t.initialized_bytes / mb,
             t.relocated_logical_bytes / mb, (unsigned long long)trimmed_payloads, trimmed_bytes / mb);
        capture_diagnostics_->ResetWindow();
        if (capture_content_) {
            const auto& t = capture_content_->totals;
            LOGR("capture parent content SAMPLED 1/64: parents/sample/closed/sampled-closed/capped/aborted/sampled-aborted "
                 "%llu/%llu/%llu/%llu/%llu/%llu/%llu; draws sampled/unsampled %llu/%llu; borrowed/empty/invalid %llu/%llu/%llu; "
                 "two-operand work %.3f MiB (256 MiB cap per sampled parent; no data reuse or population estimate)",
                 (unsigned long long)t.parents, (unsigned long long)t.sampled_parents, (unsigned long long)t.closed,
                 (unsigned long long)t.sampled_closed, (unsigned long long)t.capped_parents,
                 (unsigned long long)t.aborted, (unsigned long long)t.sampled_aborted,
                 (unsigned long long)t.sampled_draws, (unsigned long long)t.unsampled_draws,
                 (unsigned long long)t.borrowed, (unsigned long long)t.empty, (unsigned long long)t.invalid,
                 t.work_bytes / mb);
            auto counts = [&](const char* kind, const CaptureContentProbe::Counts& c) {
                LOGR("capture parent content %s: eligible %llu/%.3f MiB; candidates/layout-misses %llu/%llu; "
                     "compared %llu/%.3f MiB; equal %llu/%.3f MiB (same-draw %llu/%.3f MiB); different %llu; misses/evictions %llu/%llu; "
                     "budget-skipped %llu/%.3f MiB (payload/layout only, shader/GPU eligibility unproven; matches overlap, never sum as savings)",
                     kind, (unsigned long long)c.eligible, c.eligible_bytes / mb,
                     (unsigned long long)c.candidates, (unsigned long long)c.layout_misses,
                     (unsigned long long)c.comparisons, c.compared_bytes / mb,
                     (unsigned long long)c.matches, c.matched_bytes / mb,
                     (unsigned long long)c.same_draw_matches, c.same_draw_bytes / mb, (unsigned long long)c.differences,
                     (unsigned long long)c.misses, (unsigned long long)c.evictions,
                     (unsigned long long)c.budget_skips, c.budget_bytes / mb);
            };
            counts("spans", t.spans);
            counts("complete-bundles", t.bundles);
            capture_content_->ResetWindow();
        }
        capture_frames_ = 0;
        capture_window_ = now;
    }

    static bool enabled(const char* name, bool fallback = false) {
        const char* value = std::getenv(name);
        return value && *value ? std::strcmp(value, "1") == 0 : fallback;
    }

    // Start and renderer replacement both run on the title thread with the render worker idle.
    void ConfigureVertexCapture(app::Renderer r) {
        if (compare_geometry_ && r != app::Renderer::D3D12) {
            compare_geometry_ = compare_span_bytes_ = wide_span_bytes_ = false;
            geometry_trial.mode.store(-1, std::memory_order_relaxed);
            if (capture_spans_) capture_spans_->SetWideComparison(false);
            if (fence_spans_) fence_spans_->SetWideComparison(false);
            LOGR("Geometry trial stopped: renderer changed");
        }
        const auto policy = select_vertex_capture_ ? select_vertex_capture_(r) : app::VertexCapture{};
#ifdef _WIN32
        // The CPU write watch also works with private arena storage. The timed
        // D3D12 experiments must still stop if the renderer changes mid-run.
        portable_watch_ = policy.track_span_writes && r != app::Renderer::D3D12 &&
                          !enabled("XEX_GEOMETRY_COMPARE") && !enabled("XEX_GEOMETRY_OPTIONS");
        if (capture_spans_) geometry_compare_.Configure(*capture_spans_, policy.track_span_writes &&
            (r == app::Renderer::D3D12 || portable_watch_) && !capture_diagnostics_ && !tile_shadow_ && !tile_borrow_ &&
            !compare_span_bytes_ && !compare_containment_ && !compare_vertex_uploads_ && !compare_geometry_ &&
            !enabled("XEX_GEOMETRY_COMPARE"),
            full_screen_world_ && inner_->WorldPath() && !enabled("XEX_GEOMETRY_OPTIONS"));
        if (capture_spans_ && r == app::Renderer::D3D12 && !tile_measure_ && !early_tile_ && enabled("XEX_GEOMETRY_OPTIONS"))
            geometry_compare_.ArmOptions();
#endif
        if (!compare_span_bytes_)
            wide_span_bytes_ = enabled("XEX_SPAN_COMPARE", policy.wide_span_comparisons) && CaptureSpanCache::WideComparisonAvailable();
        if (capture_spans_) capture_spans_->SetWideComparison(wide_span_bytes_);
        if (fence_spans_) fence_spans_->SetWideComparison(wide_span_bytes_);
        if (!compare_geometry_ && (std::getenv("XEX_SPAN_COMPARE") || policy.wide_span_comparisons))
            LOGR("Capture span equality: wide=%u ordinal=%llu next_frame=%llu compare=%u available=%u",
                 unsigned(wide_span_bytes_), (unsigned long long)span_compare_ordinal_, (unsigned long long)(span_compare_frames_+1),
                 unsigned(compare_span_bytes_), unsigned(CaptureSpanCache::WideComparisonAvailable()));
        direct_vertex_bounds_ = policy.direct_bounds;
        drain_fence_draws_ = r == app::Renderer::D3D12 && !tile_shadow_ && !tile_borrow_ && !capture_diagnostics_ &&
                             enabled("XEX_DRAIN_FENCE_DRAWS", policy.reuse_fenced_vertices);
        if (direct_vertex_bounds_) LOGR("Direct vertex capture: title-proven stream bounds enabled");
        reuse_fence_spans_ = !capture_diagnostics_ && !tile_shadow_ && !tile_borrow_ &&
                             enabled("XEX_FENCE_SPAN_REUSE", policy.reuse_fenced_vertices);
        if (!reuse_fence_spans_) return;
        if (!fence_spans_) fence_spans_.reset(new (std::nothrow) CaptureSpanCache);
        reuse_fence_spans_ = bool(fence_spans_);
        if (!reuse_fence_spans_) return;
        fence_spans_->SetWideComparison(wide_span_bytes_);
        credit_fence_hits_ = enabled("XEX_FENCE_SPAN_CREDIT", policy.reuse_fenced_vertices);
        LOGR("Fence vertex reuse enabled: byte-verified computed streams within one queue release; "
             "verified-hit comparison credit=%u", unsigned(credit_fence_hits_));
    }

    // inner_ made and started, given every shader and the open queries; on the title's thread with the render thread
    // idle
    bool Start(app::Renderer r) {
        inner_ = CreateRenderer(r);
        if (!inner_ || !inner_->Init(width_, height_)) {
            LOGE("Renderer: %s could not be started", app::RendererName(r));
            inner_.reset();
            return false;
        }
        renderer_ = r;
        // Only a title with a layout on the active backend opts into the full-screen schedule.
        const bool world = inner_->WorldPath() != nullptr;
        retain_tile_banks_ = enabled("XEX_RENDER_COMBINED", world);
        full_height_world_ = enabled("XEX_FULL_HEIGHT_WORLD", world) &&
                             (r == app::Renderer::D3D12 || retain_tile_banks_);
        full_screen_world_ = enabled("XEX_FULL_SCREEN_WORLD", world);
        ConfigureVertexCapture(r);
        LOGR("Renderer: %s", app::RendererName(r));
        ForEachShader([&](Shader& s, const std::string& hlsl) { inner_->Adopt(s, hlsl); });
        if (has_gamma_) inner_->SetGammaRamp(gamma_);
        std::lock_guard lock(queue_lock_);
        for (uint32_t slot = 0; slot < kQuerySlots; slot++)
            if (open_[slot]) inner_->BeginQuery(queries_[slot]);
        for (const auto& [query, q] : extended_)
            if (q.open) inner_->BeginQueryExtended(query);
        active_renderer.store(r, std::memory_order_release);
        return true;
    }

    // the first renderer in order that starts, skip aside, and none an extension rules out; the settings keep it
    bool StartOther(app::Renderer skip) {
        for (app::Renderer r : {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan}) {
            if (r == skip || Renderer(r) != r || !Start(r)) continue;
            LOGR("Renderer: %s in place of %s", app::RendererName(r), app::RendererName(skip));
            std::lock_guard lock(app::UiLock());
            app::Get().renderer = r;
            app::Save();
            return true;
        }
        return false;
    }

    // every command run and every query the title may poll answered, then the renderer gone; the title's other
    // threads stay out, as d3d9 holds its lock through Present
    void Stop() {
        if (capture_content_) capture_content_->Abort();
        if (capture_spans_) capture_spans_->End();
        std::promise<void> ran;
        Run([&ran](Backend&, uint64_t) { ran.set_value(); });
        ran.get_future().wait();
        AnswerQueries();
        inner_.reset();
    }

    // the leaving renderer answers each ended query not answered yet and counts what each open one saw so far; one it
    // can't answer in time counts as all seen
    void AnswerQueries() {
        auto until = std::chrono::steady_clock::now() + kAnswerWait;
        std::lock_guard lock(queue_lock_);
        for (uint32_t slot = 0; slot < kQuerySlots; slot++) {
            bool ended = ended_[slot] && ended_[slot] != kNotEnded && answered_[slot] != ended_[slot];
            if (!open_[slot] && !ended) continue;
            if (open_[slot]) inner_->EndQuery(queries_[slot]);
            uint32_t samples = 0;
            bool done = inner_->QueryResult(queries_[slot], samples);
            while (!done && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
                done = inner_->QueryResult(queries_[slot], samples);
            }
            if (!done) samples = kAllSeen;
            if (open_[slot]) {
                carried_[slot] = samples;
                continue;
            }
            answered_[slot] = ended_[slot];
            answers_[slot] = samples + carried_[slot];
            polled_[slot] = kNotEnded;
        }
        // Preserve measured extended counts across renderer changes. A lost/unanswerable
        // result is an error; the scalar visibility fallback cannot stand in for a total.
        for (auto& [query, q] : extended_) {
            bool ended = q.ended && q.ended != kNotEnded && q.answered != q.ended;
            if (!q.open && !ended) continue;
            if (q.open) inner_->EndQueryExtended(query);
            QueryCounts counts{};
            QueryStatus status = q.carried_status == QueryStatus::Ready ?
                inner_->QueryResultExtended(query, counts) : q.carried_status;
            while (status == QueryStatus::Pending && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
                status = inner_->QueryResultExtended(query, counts);
            }
            if (status == QueryStatus::Pending) status = QueryStatus::Failed;
            if (q.carried_status != QueryStatus::Ready) status = q.carried_status;
            if (status == QueryStatus::Ready) AddCounts(counts, q.carried);
            if (q.open) {
                q.carried = counts;
                q.carried_status = status;
            } else {
                q.answered = q.ended;
                q.answer = counts;
                q.status = status;
                q.polled = 0;
            }
        }
    }

    void Swap(app::Renderer want) {
        app::Renderer was = renderer_;
        LOGR("Renderer: %s to %s", app::RendererName(was), app::RendererName(want));
        Stop();
        if (Start(want)) return;
        if (Start(was)) {
            std::lock_guard lock(app::UiLock());
            if (app::Get().renderer != want) return; // Reverted while starting.
            app::Get().renderer = was;
            app::Save();
        } else if (!StartOther(was)) {
            NoRenderer();
        }
    }

    // the same renderer again only when none of the others starts
    void Recover() {
        app::Renderer lost = renderer_;
        LOGE("Renderer: %s lost the GPU", app::RendererName(lost));
        Stop();
        if (!StartOther(lost) && !Start(lost)) NoRenderer();
    }

    // spare_ refills with every command the render thread finished, in one lock
    std::unique_ptr<Command> New(Op op) {
        if (spare_.empty()) {
            std::lock_guard lock(queue_lock_);
            std::swap(spare_, free_);
            free_payload_bytes_ = 0;  // the old spare was empty; each inactive pool stays within the budget
        }
        std::unique_ptr<Command> c;
        // Recycled commands are scattered across the heap. Warm only the
        // metadata of an upcoming producer-owned command, never guest buffers.
        if (op == Op::Draw && spare_.size() > 2) {
            const auto& next = spare_[spare_.size() - 3];
            if (next) {
                _mm_prefetch(reinterpret_cast<const char*>(next.get()), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&next->change_slots), _MM_HINT_T0);
                _mm_prefetch(reinterpret_cast<const char*>(&next->data), _MM_HINT_T0);
            }
        }
        if (!spare_.empty()) {
            c = std::move(spare_.back());
            spare_.pop_back();
        }
        if (!c) c = std::make_unique<Command>();
        // A different Command can become the replay parent every frame.
        // Give it the largest available list without touching active children.
        if (op == Op::TileReplay) {
            std::lock_guard lock(queue_lock_);
            for (auto& list : free_tile_lists_)
                if (list.capacity() > c->tile_commands.capacity()) list.swap(c->tile_commands);
            if (capture_spans_ && renderer_ == app::Renderer::D3D12) c->change_arena = change_pool_.Acquire();
        }
        if (c->data.IsSlice() || c->segmented) {
            c->data.ClearSlice();
            c->draw.indices = nullptr;
            c->draw.streams = nullptr;
            c->streams.clear();
        }
        c->segmented = false;
        c->span_arena = nullptr;
        c->op = op;
        c->seq = 0;
        c->draw.snapshot = 0;
        c->banks = 0;
        c->change_count = 0;
        c->shadow.reset();
        return c;
    }

    // a lock and a wake per draw cost the title more than the render thread waits for a batch; whatever the title
    // may wait on next (present, resolve, copy, query) goes at once
    uint64_t Push(Command::Child c) {
        bool now = c->op != Op::Draw && c->op != Op::Clear && c->op != Op::Signal;
        uint64_t seq = c->seq = ++recorded_;
        if (c->op == Op::Draw && !c->draw.fenced) c->draw.snapshot = seq;
        if (tiling_capture_) {
            if (c->op != Op::Draw && c->op != Op::Clear && c->op != Op::Resolve && c->op != Op::CpuRead)
                ReplayError(OpName(c->op));
            tiling_capture_->tile_commands.push_back(std::move(c));
            if (tiling_capture_->tile_commands.size() == kBatchDraws + 2 && OfferEarlyTile())
                QueueEarlyTile(*tiling_capture_);
            return seq;
        }
        // Only ordinary heap commands can be published outside tiling.
        pending_.push_back(std::unique_ptr<Command>(c.release()));
        if (auto& parent = pending_.back(); parent->capture_arena) {
            std::lock_guard lock(queue_lock_);
            parent->capture_accounted = true;
            ++arena_active_count_;
            arena_active_bytes_ += parent->capture_arena->Used();
            arena_active_capacity_ += parent->capture_arena->Capacity();
        }
        if (now || pending_.size() >= kWakeBatch) Flush();
        return seq;
    }

    void Flush() {
        if (pending_.empty()) return;
        {
            std::lock_guard lock(queue_lock_);
            for (std::unique_ptr<Command>& c : pending_) queue_.push_back(std::move(c));
        }
        pending_.clear();
        ready_.notify_one();
    }

    void Execute(Command& c) {
        if (c.banks) ran_banks_.Apply(c, state_);
        switch (c.op) {
            case Op::Draw:
                c.draw.fences = fences_.load(std::memory_order_acquire);
                inner_->Draw(state_, c.draw);
                break;
            case Op::Clear:
                inner_->Clear(state_, c.flags, c.color, c.z, c.stencil, c.has_rect ? &c.rect : nullptr);
                break;
            case Op::Resolve: inner_->Resolve(state_, c.resolve); break;
            case Op::TileReplay: ExecuteTiling(c); break;
            case Op::Copy:
            case Op::CpuRead: inner_->Copy(c.copy); break;
            case Op::Present:
                if (hitch::enabled) hitch::issued = c.issued;
                inner_->Present(c.front);
                if (compare_vertex_uploads_ && ++comparison_frames_ % 600 == 0) {
                    share_vertex_uploads_ = !share_vertex_uploads_;
                    LOGR("Parent vertex upload comparison: enabled=%u frame=%llu", unsigned(share_vertex_uploads_),
                         (unsigned long long)comparison_frames_);
                }
                break;
            case Op::GammaRamp:
                std::memcpy(&gamma_, c.data.data(), sizeof(gamma_));
                inner_->SetGammaRamp(gamma_);
                has_gamma_ = true;
                break;
            case Op::BeginQuery: inner_->BeginQuery(c.query); break;
            case Op::EndQuery: inner_->EndQuery(c.query); break;
            case Op::Poll: Answer(c); break;
            case Op::BeginQueryExtended: inner_->BeginQueryExtended(c.query); break;
            case Op::EndQueryExtended: inner_->EndQueryExtended(c.query); break;
            case Op::PollExtended: AnswerExtended(c); break;
            case Op::Signal:
                fences_.fetch_add(1, std::memory_order_release);
                PassFence(c.where, c.value);
                break;
            case Op::EarlyTile:
            case Op::Job:
                c.job(*inner_, fences_.load(std::memory_order_acquire));
                c.job = nullptr;  // what it holds is the title's again
                break;
        }
    }

    // a draw with the state it runs in, kept for the renderer to record with the draws around it; of the float
    // and texture fetch constants only the blocks its shaders read
    struct TileDrawBanks {
        uint64_t read[4];
        uint8_t controls[kBankTotal - kBankAt[kBools]];
    };
    void FillKept(size_t slot, const State& state, const DrawArgs& draw, const ReplayTile* tile,
                  TileDrawBanks* retained = nullptr, bool replay = false) {
        Kept& k = kept_[slot];
        k.prepared = &k.state;
        if (&state == &state_) {
            static_cast<StateRest&>(k.state) = state;
            const auto& coverage = ran_banks_.Coverage();
            // Fixed copy sizes for the XDK 4802 bank prefixes. A restored tile may
            // have shorter banks, so include old tails that this slot must clear.
            constexpr std::array<uint8_t, 8> common{2, 1, 3, 1, 2, 3, 5, 1};
            constexpr size_t stride = RegisterCoverage::kBankBytes / sizeof(uint32_t);
            bool wide = false;
            for (size_t i = 0; i < common.size(); ++i)
                wide |= std::max(coverage.blocks[i], k.coverage.blocks[i]) > common[i];
            if (!wide) {
                for (size_t i = 0; i < common.size(); ++i)
                    std::memcpy(k.state.regs + i * stride, state.regs + i * stride, common[i] * kBlock);
            } else {
                for (size_t i = 0; i < coverage.blocks.size(); ++i) {
                    const size_t bytes = std::max(coverage.blocks[i], k.coverage.blocks[i]) * kBlock;
                    std::memcpy(k.state.regs + i * stride, state.regs + i * stride, bytes);
                }
            }
            k.coverage = coverage;
        } else {
            // Shared-pass scratch visits can supply state from a separate bank decoder.
            std::memcpy(&k.state, &state, sizeof(State));
            k.coverage.blocks.fill(RegisterCoverage::kBankBytes / kBlock);
        }
        if (tile && !LocalizeTiledState(k.state, state, *tile)) ReplayError("window offset outside signed 15-bit range");
        // Both tiles replay this same immutable command from identical bank baselines.
        // Keep the small control banks and shader read plan. Float banks stay batch-local.
        if (retained && replay) {
            if (state.consts) {
                CopyBlocks(state.consts, k.banks, retained->read);
                k.state.consts = k.banks;
            }
            if (state.bools) k.state.bools = retained->controls;
            if (state.loops) k.state.loops = retained->controls + (kBankAt[kLoops] - kBankAt[kBools]);
            if (state.fetch) k.state.fetch = retained->controls + (kBankAt[kFetch] - kBankAt[kBools]);
            k.draw = &draw;
            return;
        }
        const ShaderInfo& vs = inner_->Info(state.vs);
        const ShaderInfo* ps = state.ps ? &inner_->Info(state.ps) : nullptr;
        uint64_t read[4] = {vs.constants[0], vs.constants[1]};
        if (ps) {
            read[2] = ps->constants[0];
            read[3] = ps->constants[1];
        }
        uint8_t* banks = k.banks;
        if (state.consts) {
            CopyBlocks(state.consts, banks, read);
            k.state.consts = banks;
        }
        if (retained) std::memcpy(retained->read, read, sizeof(read));
        uint8_t* controls = retained ? retained->controls : banks + (kBankAt[kBools] - kRegBytes);
        auto keep = [&](const uint8_t* from, const uint8_t*& to, uint32_t bank) {
            if (!from) return;
            uint8_t* at = controls + (kBankAt[bank] - kBankAt[kBools]);
            std::memcpy(at, from, kBankBytes[bank]);
            to = at;
        };
        keep(state.bools, k.state.bools, kBools);
        keep(state.loops, k.state.loops, kLoops);
        if (sparse_kept_fetch_ && state.fetch) {
            // Match Banks::Record. Vertex streams are already in DrawArgs. The backend still
            // requires a non-null bank for draws with no texture reads.
            uint64_t fetches[1] = {state.vs->TextureFetchBlocks()};
            if (ps) fetches[0] |= state.ps->TextureFetchBlocks();
            uint8_t* at = controls + (kBankAt[kFetch] - kBankAt[kBools]);
            CopyBlocks(state.fetch, at, fetches);
            k.state.fetch = at;
        } else {
            keep(state.fetch, k.state.fetch, kFetch);
        }
        k.draw = &draw;
    }

    void Keep(Command& c, const State& state, const ReplayTile* tile = nullptr,
              TileDrawBanks* retained = nullptr, bool replay = false) {
        FillKept(kept_count_, state, c.draw, tile, retained, replay);
        ++kept_count_;
        kept_last_ = c.seq;
    }

    DrawSource KeptSource() const {
        return [group = kept_.data()](size_t i, const State*& s, const DrawArgs*& a) {
            s = group[i].prepared;
            a = group[i].draw;
        };
    }

    // the kept draws recorded, then counted as run
    void DrawKept(bool report = true) {
        if (!kept_count_) return;
        if (kept_count_ > kBatchDraws) inner_->DrawAdjacentTileGroups(kBatchDraws, kept_count_, KeptSource());
        else inner_->DrawBatch(kept_count_, KeptSource());
        kept_count_ = 0;
        if (report) ran_.store(kept_last_, std::memory_order_release);
    }

    bool CanPrepareAhead() {
        if (ahead_failed_ || !inner_->BatchesAhead()) return false;
        if (!recording_.empty()) return true;
        try { recording_.resize(kBatchDraws); }
        catch (const std::bad_alloc&) {
            ahead_failed_ = true;
            LOGR("Draw preparation overlap disabled: second batch allocation failed");
            return false;
        }
        return true;
    }

    static const char* SharedTileDrawLimit(const Command& c) {
        const auto& s = c.state;
        if (c.op != Op::Draw) return "non-draw";
        if (!s.tile_target || !TileSelected(s.tile_select, 0) || !TileSelected(s.tile_select, 1)) return "tile selection";
        if (!c.draw.snapshot || c.draw.fenced) return "geometry ownership";
        if (!s.vs || !s.ps || s.link.vpos_reg >= 0 || s.link.motion) return "shader linkage";
        const auto& vs = s.vs->info;
        const auto& ps = s.ps->info;
        // A texture can change during the upper tile's remaining resolves before the original lower draw.
        if (!vs.textures.empty() || !ps.textures.empty()) return "sampled texture";
        if (vs.unknown || ps.unknown || vs.memexport || ps.memexport || ps.exports != 1 || ps.writes_depth)
            return "shader outputs";
        return nullptr;
    }

    void NoteSharedTile(const char* reason, size_t draws, const Command& c) {
        for (const char*& seen : shared_tile_reports_) {
            if (seen && std::strcmp(seen, reason) == 0) return;
            if (seen) continue;
            seen = reason;
            LOGR("layered tile trial: %s, prefix=%zu op=%s select=%x target=%u clear=%x vs=%016llx ps=%016llx "
                 "fenced=%u snapshot=%llu vpos=%d",
                 reason, draws, OpName(c.op), c.banks ? c.state.tile_select : 0, unsigned(c.banks && c.state.tile_target),
                 c.op == Op::Clear ? c.flags : 0, (unsigned long long)(c.op == Op::Draw && c.state.vs ? c.state.vs->hash : 0),
                 (unsigned long long)(c.op == Op::Draw && c.state.ps ? c.state.ps->hash : 0),
                 unsigned(c.op == Op::Draw && c.draw.fenced), (unsigned long long)c.draw.snapshot,
                 c.op == Op::Draw ? int(c.state.link.vpos_reg) : -1);
            return;
        }
    }

    size_t BeginSharedTileDraws(Command& span, const Command& clear) {
        if (!WholeSharedTileClear(state_, clear.flags, clear.has_rect ? &clear.rect : nullptr, span.tiles)) {
            NoteSharedTile("incomplete two-tile clear", 0, clear);
            return 0;
        }
        const std::span<const Rect, 2> tiles(span.tiles.data(), 2);
        Banks probe_banks = ran_banks_;
        State probe = state_;
        const uint64_t fences = fences_.load(std::memory_order_acquire);
        size_t end = 1;
        for (; end < span.tile_commands.size(); ++end) {
            Command& c = *span.tile_commands[end];
            if (const char* reason = SharedTileDrawLimit(c)) {
                NoteSharedTile(reason, end - 1, c);
                break;
            }
            probe_banks.Apply(c, probe);
            if (!inner_->CanLayerDepthNormalDraw(probe, tiles)) {
                NoteSharedTile("title or backend draw filter", end - 1, c);
                break;
            }
            // As for an ordinary tiled draw. The parent owns each command and its immutable geometry until join.
            c.draw.fences = fences;
            c.draw.vertex_parent = share_vertex_uploads_ && c.segmented ? span.seq : 0;
        }
        if (end == 1) return 0;
        auto visit = [&](const SharedTileVisitor& draw) {
            // Every visit (including a preflight that stops early) starts immediately after the same clear.
            // These scratch banks never advance the live delta stream; ordinary replay advances it below.
            Banks banks = ran_banks_;
            State state = state_;
            for (size_t i = 1; i < end; ++i) {
                const Command& c = *span.tile_commands[i];
                banks.Apply(c, state);
                if (!draw(state, c.draw)) return false;
            }
            return true;
        };
        const size_t draws = end - 1;
        auto batches = [&](const SharedTileBatchVisitor& record) {
            // The original clear flushed ordinary kept draws. Only the scratch slots are borrowed, never their
            // ordinary count or retirement sequence. A consumer joins its workers before these slots are reused.
            const size_t groups = 1 + (draws - 1) / kBatchDraws;
            const size_t group_size = draws / groups, larger_groups = draws % groups;
            size_t group = 0, slot = 0;
            return visit([&](const State& state, const DrawArgs& draw) {
                FillKept(slot, state, draw, nullptr);
                ++slot;
                if (slot != group_size + (group < larger_groups)) return true;
                bool done = record(slot, [&](size_t i, const State*& s, const DrawArgs*& a) {
                    s = &kept_[i].state;
                    a = kept_[i].draw;
                });
                slot = 0;
                ++group;
                return done;
            });
        };
        bool submitted = inner_->BeginLayeredDepthNormal(state_, tiles, clear.color, clear.z, clear.stencil, draws, visit, batches);
        NoteSharedTile(submitted ? "shared upper installed" : "upper backend fallback", end - 1, *span.tile_commands[1]);
        return submitted ? end - 1 : 0;
    }

    // A published slot already passed SkinnedStrip24 and the interleaved
    // CopyDraw checks. Validate every current view before reading the hint.
    static bool ReuseActor(const DrawArgs& a, const ShaderInfo& vs, Command& c, CaptureSpanCache& spans,
                           CaptureSpanCache::ActorSlot*& seed) noexcept {
        const size_t n = vs.fetches.size();
        if (!a.indices || a.index32 || a.index_endian > 1 || a.prim != kPrimTriangleStrip ||
            a.count < 1024 || a.count > 8192 || !a.streams || a.streams[0].fetch.stride != 24 ||
            vs.unknown || vs.memexport || vs.fetch_anywhere || !SkinnedStrip24(a, n)) return false;
        const auto& raw = *a.streams;
        if (!raw.data || raw.first || raw.size < CaptureSpanCache::kContainmentMinimum ||
            raw.size > UINTPTR_MAX - uintptr_t(raw.data)) return false;
        const uint32_t bytes = a.count * 2;
        auto& slot = spans.ActorSlotFor(a.indices, bytes);
        seed = &slot;
        const auto* saved = slot.descriptors;
        if (!saved || slot.source != a.indices || slot.bytes != bytes || slot.endian != a.index_endian ||
            slot.shader != c.state.vs || slot.attributes != n || slot.base_vertex != a.base_vertex ||
            raw.size != slot.size) return false;
        for (size_t i = 1; i < n; ++i) {
            const auto& other = a.streams[i];
            if (other.data != raw.data || other.size != raw.size || other.first || other.fetch.stride != 24) return false;
        }
        // Both declarations are canonical. SkinnedStrip24 already verified all
        // offsets, swizzles, formats and endian fields. Never trust pointer identity.
        if (!spans.ProveActor(slot, {raw.data, 24, saved->first, saved->size}, saved->data)) return false;
        c.draw = a;
        c.draw.vertex_parent = c.draw.snapshot = 0;
        c.draw.indices = slot.owned;
        c.draw.index_min16 = slot.lo;
        c.draw.index_max16 = slot.hi;
        c.draw.shared_indices = true;
        c.draw.streams = saved;
        c.data.SetSlice(std::span(slot.owned, bytes));
        c.actor_attributes = uint8_t(n);
        c.segmented = true;
        seed = nullptr;
        return true;
    }

    static void PublishActor(CaptureSpanCache& spans, CaptureSpanCache::ActorSlot& slot,
                             const DrawArgs& a, const Command& c) noexcept {
        // Only interleaved CopyDraw can set shared_indices on a 24-byte strip.
        if (!c.segmented || !c.draw.shared_indices || c.draw.indices != slot.owned ||
            c.draw.index_min16 > c.draw.index_max16 || c.draw.index_max16 == UINT16_MAX ||
            !c.draw.streams || c.draw.streams != c.streams.data()) return;
        const auto& first = c.streams.front();
        if (!spans.LocateActor(slot, {a.streams->data, 24, first.first, first.size}, first.data)) return;
        slot.descriptors = c.draw.streams;
        slot.shader = c.state.vs;
        slot.size = a.streams->size;
        slot.base_vertex = a.base_vertex;
        slot.attributes = uint8_t(c.streams.size());
    }

    bool OfferEarlyTile() const {
#ifdef _WIN32
        if (geometry_compare_.Early()) return true;
#endif
        return early_tile_;
    }

    void QueueEarlyTile(Command& span) {
        if (renderer_ != app::Renderer::D3D12 || capture_content_ || capture_diagnostics_ ||
            span.tiles.size() != 2 || span.tile_commands[0]->op != Op::Clear ||
            span.tile_commands.back()->op != Op::Draw || !pending_.empty()) return;
        try {
            // EndTiling must be able to transfer the last owner to pending_
            // without an allocation after we publish pointers into this span.
            pending_.reserve(1);
            auto head = std::make_unique<EarlyTile>();
            std::copy_n(span.tiles.begin(), 2, head->tiles.begin());
            for (size_t i = 0; i < head->commands.size(); ++i) head->commands[i] = span.tile_commands[i].get();
            auto work = New(Op::EarlyTile);
            work->job = [this, ptr = head.get()](Backend&, uint64_t fences) { ExecuteEarlyTile(*ptr, fences); };
            {
                std::lock_guard lock(queue_lock_);
                queue_.push_back(std::move(work));
                span.early = std::move(head);
            }
            ready_.notify_one();
        } catch (const std::bad_alloc&) {
            // Nothing was published. EndTiling will run both tiles normally.
        }
    }

    void ExecuteEarlyTile(EarlyTile& head, uint64_t fences) {
        if (!inner_->BatchesDraws() || inner_->CanLayerDepthNormal() || inner_->BatchesAdjacentTiles()) return;
        head.started = EarlyTile::Clock::now();
        const auto& clear = *head.commands.front();
        const auto tile = MakeReplayTile(head.tiles[0]);
        const Banks baseline = ran_banks_;
        const State initial = state_;
        std::array<DrawArgs, kBatchDraws> draws;
        // No backend side effects until every draw and the following state
        // have passed the same localization checks as an ordinary full group.
        const bool valid = [&] {
            ran_banks_.Apply(clear, state_);
            if (!WholeSharedTileClear(state_, clear.flags, clear.has_rect ? &clear.rect : nullptr, head.tiles)) return false;
            for (size_t i = 0; i < kBatchDraws; ++i) {
                const Command& c = *head.commands[i + 1];
                if (SharedTileDrawLimit(c)) return false;
                ran_banks_.Apply(c, state_);
                if (!inner_->CanLayerDepthNormalDraw(state_, head.tiles)) return false;
                draws[i] = c.draw;
                draws[i].fences = fences;
                draws[i].vertex_parent = share_vertex_uploads_ && c.segmented ? clear.seq : 0;
                FillKept(i, state_, draws[i], &tile);
            }
            const Command& next = *head.commands.back();
            if (!TileSelected(next.state.tile_select, 0)) return false;
            ran_banks_.Apply(next, state_);
            State lookahead = state_;
            return LocalizeTiledState(lookahead, tile);
        }();
        ran_banks_ = baseline;
        state_ = initial;
        if (!valid) return;
        // Rebuild the clear's own external banks, which the preflight advanced.
        ran_banks_.Apply(clear, state_);
        State local = state_;
        if (!LocalizeTiledState(local, tile)) ReplayError("invalid early clear localization");
        Rect rect = clear.rect;
        if (clear.has_rect) rect = LocalizeTileRect(rect, tile);
        inner_->Clear(local, clear.flags, clear.color, clear.z, clear.stencil, clear.has_rect ? &rect : nullptr);
        ran_banks_ = baseline;
        state_ = initial;
        kept_count_ = kBatchDraws;
        DrawKept(false);
        head.completed = EarlyTile::Clock::now();
        head.submitted = true;
    }

    // A normal pass and a material pass share the entire depth/stencil surface. Only the
    // small lighting bridge and the screen-space suffix need individual tile coordinates.
    struct WorldPlan {
        size_t normal_end = 1, color = 0, effects = 0, output = 0;
        size_t lit[2] = {}; // second scratch resolve, after the tile's shadow composite
        ResolveArgs depth{}, scratch{}, final_depth{}, final_color{};
        size_t quads[4][2] = {};
        const char* local_reason = "disabled";
        size_t rejected = 0, skipped_suffix = 0;
    };

    static bool SameRegion(Rect a, Rect b) {
        return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2;
    }

    static bool BothTiles(const Command& c) {
        return TileSelected(c.state.tile_select, 0) && TileSelected(c.state.tile_select, 1);
    }

    // Match the two predicated streams by draw order, including the post-outline
    // particles. The guest may interleave their commands and bank changes.
    static bool PairedWorldDraws(const Command& span, const WorldPlan& p, size_t first, size_t end) {
        auto next = [&](size_t& i, unsigned tile) -> const Command* {
            while (i < end) {
                const auto& c = *span.tile_commands[i++];
                if (c.op == Op::Draw && TileSelected(c.state.tile_select, tile)) return &c;
            }
            return nullptr;
        };
        size_t a = first, b = first;
        for (;;) {
            const auto* u = next(a, 0);
            const auto* l = next(b, 1);
            if (!u || !l) return u == l;
            if (u == l) continue;
            if (u->state.vs != l->state.vs || u->state.ps != l->state.ps ||
                u->state.tile_target != l->state.tile_target || u->draw.count != l->draw.count ||
                u->draw.prim != l->draw.prim || bool(u->draw.indices) != bool(l->draw.indices) ||
                u->draw.index32 != l->draw.index32 || u->draw.index_endian != l->draw.index_endian ||
                u->draw.start != l->draw.start || u->draw.base_vertex != l->draw.base_vertex) return false;
            // Only validated upper and lower strips for the same screen role may differ.
            // next() leaves each cursor just past the selected command.
            if (u->draw.count == 4 && u->draw.prim == kPrimTriangleStrip) {
                bool screen = false;
                for (const auto& role : p.quads) {
                    const bool upper = role[0] == a - 1;
                    if (upper != (role[1] == b - 1)) return false;
                    screen |= upper;
                }
                if (screen) continue;
            }
            if (u->draw.indices && std::memcmp(u->draw.indices, l->draw.indices,
                size_t(u->draw.count) * (u->draw.index32 ? 4 : 2))) return false;
            const auto upper = u->Streams(), lower = l->Streams();
            if (upper.size() != lower.size()) return false;
            for (size_t i = 0; i < upper.size(); ++i) {
                const auto& a = upper[i];
                const auto& b = lower[i];
                if (a.first != b.first || a.size != b.size || a.size < a.first || a.endian != b.endian ||
                    std::memcmp(&a.fetch, &b.fetch, sizeof(a.fetch))) return false;
                if (a.data == b.data) continue;
                if (!a.data || !b.data) return false;
                if (i && a.data == upper[0].data && b.data == lower[0].data &&
                    a.first == upper[0].first && a.size == upper[0].size) continue;
                if (std::memcmp(a.data, b.data, a.size - a.first)) return false;
            }
        }
    }

    static const char* ScreenDraw(const WorldLayout& layout, WorldPlan& p, const State& s,
                                  const Command& c, size_t i) {
        const bool upper = TileSelected(s.tile_select, 0), lower = TileSelected(s.tile_select, 1);
        const int tile = upper && lower ? -1 : (lower ? 1 : 0);
        if (!upper && !lower) return "unused predicate";
        if (i < p.color) {
            if (tile < 0) return "shared local draw";
            if (s.tile_target) {
                if (p.quads[0][tile] || !layout.quad(s, c.draw, 0, tile, nullptr)) return "shadow strip";
                p.quads[0][tile] = i;
            } else {
                const bool downsample = !p.quads[1][tile];
                if (downsample) {
                    if (!layout.quad(s, c.draw, 1, tile, nullptr)) return "downsample strip";
                    p.quads[1][tile] = i;
                }
                if (upper && !layout.lighting(s, nullptr, nullptr, downsample)) return "light transform";
            }
            return nullptr;
        }
        if (tile >= 0 && c.draw.count == 4) {
            for (unsigned role : {2u, 3u}) {
                if (!p.quads[role][tile] && layout.quad(s, c.draw, role, tile, nullptr)) {
                    p.quads[role][tile] = i;
                    return nullptr;
                }
            }
        }
        if (!layout.effect(s, nullptr, p.scratch.dst_base, p.depth.dst_base, tile)) return "effect coordinates";
        return nullptr;
    }

    // No GPU work until the entire sequence, including the output resolves, has been validated.
    const char* PlanWorld(const Command& span, const WorldLayout& layout, WorldPlan& p, size_t& at) const {
        const auto& cmds = span.tile_commands;
        const auto n = cmds.size();
        auto draws = [&](size_t i) { return i < n && cmds[i]->op == Op::Draw && cmds[i]->state.tile_target; };
        if (!layout.coordinates || !SameRegion(span.tiles[0], layout.upper) || !SameRegion(span.tiles[1], layout.lower) ||
            !n || cmds[0]->op != Op::Clear) return "layout";
        while (draws(p.normal_end)) ++p.normal_end;
        for (size_t i = p.normal_end; i < n; ++i)
            if (!cmds[i]->state.tile_target) p.color = i + 1;
        if (p.normal_end <= 1 || p.color <= p.normal_end || !draws(p.color)) return "world boundaries";
        p.effects = p.color;
        while (draws(p.effects) && BothTiles(*cmds[p.effects])) ++p.effects;
        p.output = p.effects;
        while (draws(p.output)) ++p.output;
        if (p.effects == p.color || p.output == n) return "material boundaries";

        const Rect full{0, 0, layout.upper.x2, layout.lower.y2};
        // Each tile must write the corresponding region of the same guest texture. Scratch
        // resolves are the exception: both tiles write a local texture at (0,0).
        auto combine = [&](ResolveArgs& combined, const ResolveArgs& r, unsigned tile, bool scratch) {
            if (!r.dst_base || r.dst_faces != 1 || r.dst_face || r.dst_x ||
                r.dst_pitch != uint32_t(full.x2) || r.dst_height != uint32_t(scratch ? layout.upper.y2 : full.y2) ||
                !SameRegion(r.rect, span.tiles[tile]) || r.dst_y != (scratch ? 0 : r.rect.y1)) return false;
            if (combined.dst_base) {
                if (combined.dst_base != r.dst_base || combined.source != r.source ||
                    combined.dst_format != r.dst_format || combined.swap != r.swap || combined.exp_bias != r.exp_bias)
                    return false;
                if (!scratch && r.clear && (combined.clear_z != r.clear_z || combined.clear_stencil != r.clear_stencil ||
                    std::memcmp(combined.clear_color, r.clear_color, sizeof(r.clear_color)))) return false;
            }
            combined = r;
            combined.rect = full;
            combined.dst_y = 0;
            combined.dst_height = uint32_t(full.y2);
            combined.clear = 0;
            return true;
        };
        uint32_t lights[2]{};
        for (unsigned tile = 0; tile < 2; ++tile) {
            unsigned step = 0, half_depth = 0, half_color = 0;
            for (at = p.normal_end; at < p.color; ++at) {
                const auto& c = *cmds[at];
                if (c.op == Op::CpuRead) return "readback";
                if (!TileSelected(c.state.tile_select, tile)) continue;
                if (!c.state.tile_target) {
                    if (step != 5) return "lighting order";
                    if (c.op == Op::Resolve) {
                        const auto& r = c.resolve;
                        const Rect t = span.tiles[tile];
                        if (!r.dst_base || r.dst_pitch * 2 != uint32_t(t.x2) ||
                            r.dst_height * 2 != uint32_t(t.y2 - t.y1) || r.dst_faces != 1 ||
                            r.dst_x || r.dst_y || !SameRegion(r.rect, {0,0,t.x2/2,(t.y2-t.y1)/2}))
                            return "lighting size";
                        if (r.source == 4) ++half_depth;
                        else if (r.source == 0 && (!lights[tile] || lights[tile] == r.dst_base)) {
                            ++half_color;
                            lights[tile] = r.dst_base;
                        } else return "lighting attachment";
                    } else if (c.op != Op::Draw && c.op != Op::Clear) return "lighting command";
                    continue;
                }
                if (step == 2 && c.op == Op::Draw && c.draw.count == 4) { ++step; continue; }
                if (step == 4 && c.op == Op::Clear && c.flags == 1 && !c.color[0] && !c.color[1] &&
                    !c.color[2] && !c.color[3]) { ++step; continue; }
                if (c.op != Op::Resolve) return "normal sequence";
                auto r = c.resolve;
                if (!ClipResolveToTiles(r, span.tiles[tile])) return "normal region";
                if (step == 0 && r.source == 4 && !r.clear && combine(p.depth, r, tile, false)) ++step;
                else if ((step == 1 || step == 3) && r.source == 0 && r.dst_format == 6 &&
                         combine(p.scratch, r, tile, true)) {
                    if (step == 3) p.lit[tile] = at;
                    ++step;
                    if (r.clear) {
                        if (step != 4 || r.clear != 1 || r.clear_color[0] || r.clear_color[1] ||
                            r.clear_color[2] || r.clear_color[3]) return "normal clear";
                        ++step;
                    }
                } else return "normal resolve";
            }
            if (step != 5 || half_depth != 1 || half_color != 2) return "lighting coverage";
            step = 0;
            for (at = p.output; at < n; ++at) {
                const auto& c = *cmds[at];
                if (!TileSelected(c.state.tile_select, tile)) continue;
                if (!c.state.tile_target || c.op != Op::Resolve) return "output command";
                auto r = c.resolve;
                if (!ClipResolveToTiles(r, span.tiles[tile])) return "output region";
                if (!step && r.source == 4 && !r.clear && combine(p.final_depth, r, tile, false)) ++step;
                else if (step == 1 && r.source == 0 && r.clear == (1 | kClearZ | kClearStencil) &&
                         combine(p.final_color, r, tile, false)) ++step;
                else return "output resolve";
            }
            if (step != 2) return "output coverage";
        }
        if (lights[0] == lights[1] || lights[0] == p.scratch.dst_base || lights[1] == p.scratch.dst_base ||
            p.scratch.dst_base == p.depth.dst_base) return "scratch alias";

        if (full_screen_world_ && layout.quad && layout.lighting && layout.effect)
            p.local_reason = nullptr;
        Banks banks = ran_banks_;
        State probe = state_;
        for (at = 0; at < n; ++at) {
            const auto& c = *cmds[at];
            if (c.op == Op::CpuRead) return "readback";
            // Normal draws need only the attachment registers and their recorded
            // metadata. Carry all deltas forward for the first lighting command.
            const bool normal = at > 0 && at < p.normal_end;
            if (normal) banks.ApplyChanges(c, probe);
            else banks.Apply(c, probe);
            if (!at && !WholeSharedTileClear(probe, c.flags, c.has_rect ? &c.rect : nullptr, span.tiles))
                return "partial clear";
            if (c.op == Op::Draw && (!c.draw.snapshot || c.draw.fenced || !c.state.vs || c.state.link.motion ||
                c.state.vs->info.memexport || (c.state.ps && c.state.ps->info.memexport))) return "draw ownership";
            if (!p.local_reason && c.op == Op::Draw &&
                ((at >= p.normal_end && at < p.color) || at >= p.effects)) {
                p.local_reason = ScreenDraw(layout, p, probe, c, at);
                if (p.local_reason) p.rejected = at;
                if (at >= p.effects && TileSelected(c.state.tile_select, 1)) ++p.skipped_suffix;
            }
            if (!c.state.tile_target) continue;
            if (probe.Reg(kRbSurfaceInfo) != layout.surface || probe.Reg(kRbColorInfo) != layout.color ||
                probe.Reg(kRbDepthInfo) != layout.depth) return "attachments";
            if (normal && (!BothTiles(c) || c.state.link.vpos_reg >= 0))
                return "normal predicate";
            if (at >= p.color && at < p.effects && probe.ps &&
                !layout.coordinates(probe, probe.ps->info, nullptr, p.scratch.dst_base)) return "material coordinates";
        }
        if (!p.local_reason) for (unsigned tile = 0; tile < 2; ++tile) {
            if (!p.quads[0][tile] || !p.quads[1][tile] || !p.quads[2][tile] ||
                p.quads[3][tile] <= p.quads[2][tile]) p.local_reason = "screen strip coverage";
        }
        if (!p.local_reason && (!PairedWorldDraws(span, p, p.normal_end, p.color) ||
                                !PairedWorldDraws(span, p, p.effects, p.output)))
            p.local_reason = "draw pairing";
        return nullptr;
    }

    // Empty deltas prove equal registers and bank contents only for consecutive commands.
    // Bank pointers come from Apply, so compare their presence and the remaining state fields.
    static bool SameWorldState(const Command& a, const Command& b) {
        if (!b.Changes().empty() || a.banks != b.banks) return false;
        const auto& x = a.state;
        const auto& y = b.state;
        return x.vs == y.vs && x.ps == y.ps && x.link.vpos_reg == y.link.vpos_reg && x.link.motion == y.link.motion &&
            !std::memcmp(x.link.export_map, y.link.export_map, sizeof(x.link.export_map)) &&
            x.tiled_width == y.tiled_width && x.tiled_height == y.tiled_height &&
            x.tile_select == y.tile_select && x.tile_target == y.tile_target && SameRegion(x.predicated, y.predicated) &&
            !std::memcmp(x.kept_regs, y.kept_regs, sizeof(x.kept_regs)) &&
            !std::memcmp(x.changed_regs, y.changed_regs, sizeof(x.changed_regs)) &&
            !std::memcmp(x.clip_planes, y.clip_planes, sizeof(x.clip_planes));
    }

    void DrawWorld(Command& c, const ReplayTile& region, uint32_t height, uint64_t parent, const WorldLayout* layout = nullptr,
                   uint32_t scratch = 0, const Command* previous = nullptr) {
        if (kept_count_ == kBatchDraws) DrawKept(false);
        c.draw.vertex_parent = share_vertex_uploads_ && c.segmented ? parent : 0;
        c.draw.fences = fences_.load(std::memory_order_acquire);
        if (previous && kept_count_ && SameWorldState(*previous, c)) {
            // Only WorldAhead offers a previous draw. Its localized state and material
            // adjustment are final, with the same lifetime as this entire recording group.
            auto& k = kept_[kept_count_];
            k.prepared = kept_[kept_count_ - 1].prepared;
            k.draw = &c.draw;
            ++kept_count_;
            kept_last_ = c.seq;
            return;
        }
        Keep(c, state_, &region);
        auto& k = kept_[kept_count_ - 1];
        if (k.state.tile_target) k.state.tiled_height = height;
        if (layout && state_.ps && !layout->coordinates(state_, state_.ps->info, k.banks, scratch))
            ReplayError("material changed after validation");
    }

    // Only the two prevalidated, unpredicated geometry ranges. Never look
    // through a screen strip, lighting change, resolve or scratch transition.
    bool WorldAhead(Command& span, size_t first, size_t end, const ReplayTile& whole,
                    const WorldLayout* layout = nullptr, uint32_t scratch = 0) {
        if (end - first <= kBatchDraws || kept_count_ || !inner_->BatchesDraws() || !CanPrepareAhead()) return false;
        auto prepare = [&] {
            const size_t stop = first + WorldGroupSize(end - first);
            const Command* previous = nullptr;
            for (; first < stop; ++first) {
                // Warm the command header first, then its first active block.
                // Stay inside this group of validated, renderer-owned draws.
                if (stop - first > 4) {
                    const auto& ahead = *span.tile_commands[first + 4];
                    _mm_prefetch(reinterpret_cast<const char*>(&ahead.state), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(&ahead.tiled_changes), _MM_HINT_T0);
                }
                if (stop - first > 2) {
                    const auto& soon = *span.tile_commands[first + 2];
                    if (soon.change_count) _mm_prefetch(reinterpret_cast<const char*>(soon.Changes().data()), _MM_HINT_T0);
                }
                Command& c = *span.tile_commands[first];
                ran_banks_.Apply(c, state_);
                DrawWorld(c, whole, whole.rect.y2, span.seq, layout, scratch, previous);
                previous = &c;
            }
        };
        prepare();
        while (first < end) {
            auto current = KeptSource();
            recording_.swap(kept_); // leave every bank pointer in the active group stable
            const size_t count = std::exchange(kept_count_, 0);
            const uint64_t epoch = fences_.load(std::memory_order_acquire);
            inner_->DrawBatchAhead(count, current, std::ref(prepare));
            // PassSignals may have advanced during preparation. Only the next
            // group's draws are pending, and all workers have joined.
            const uint64_t now = fences_.load(std::memory_order_acquire);
            if (now != epoch) for (size_t i = first - kept_count_; i < first; ++i)
                span.tile_commands[i]->draw.fences = now;
        }
        return true; // leave the final group for the ordinary boundary flush
    }

    // Each strip has a different lifetime from the original captured vertices.
    // Flush the small batch before this stack-backed replacement leaves scope.
    void ScreenQuad(const WorldLayout& layout, Command& c, unsigned role, const ReplayTile& whole) {
        alignas(16) uint8_t vertices[128];
        if (!layout.quad(state_, c.draw, role, 0, vertices)) ReplayError("validated screen strip changed");
        StreamFetch streams[]{c.draw.streams[0], c.draw.streams[1]};
        streams[0].data = streams[1].data = vertices;
        DrawArgs draw = c.draw;
        draw.streams = streams;
        draw.vertex_parent = 0;
        draw.snapshot = 0;
        draw.fences = fences_.load(std::memory_order_acquire);
        State local = state_;
        if (role == 1) {
            if (!layout.lighting(state_, &local, nullptr, true)) ReplayError("validated downsample changed");
        } else LocalizeTiledState(local, whole);
        DrawKept(false);
        inner_->Draw(local, draw);
    }

    // Both half-size resolves must see the same bindings. Never cross a clear, a
    // skipped command, or a change of register banks to find a matching color.
    static bool AdjacentLightResolves(const Command& depth, const Command& color) {
        const auto& d = depth.resolve;
        const auto& c = color.resolve;
        return d.source == 4 && !d.clear && color.op == Op::Resolve && c.source == 0 &&
            !color.state.tile_target && color.state.tile_select == depth.state.tile_select &&
            !depth.state.tiled_width && !depth.state.tiled_height && !color.state.tiled_width &&
            !color.state.tiled_height && SameRegion(depth.state.predicated, {}) &&
            SameRegion(color.state.predicated, {}) && color.Changes().empty() &&
            !d.dst_face && !c.dst_face && d.dst_base != c.dst_base;
    }

    void CombinedScreen(Command& span, const WorldLayout& layout, const WorldPlan& p, const ReplayTile& whole) {
        const uint32_t height = whole.rect.y2;
        const Rect half{0,0,whole.rect.x2 / 2, whole.rect.y2 / 2};
        const float black[4]{};
        for (size_t i = p.normal_end; i < p.output; ++i) {
            if (i == p.color && WorldAhead(span, i, p.effects, whole, &layout, p.scratch.dst_base)) {
                i = p.effects - 1;
                continue;
            }
            Command& c = *span.tile_commands[i];
            ran_banks_.Apply(c, state_);
            if (!TileSelected(state_.tile_select, 0)) continue;
            if (c.op == Op::Draw) {
                if (i == p.quads[0][0]) ScreenQuad(layout, c, 0, whole);
                else if (i == p.quads[1][0]) ScreenQuad(layout, c, 1, whole);
                else if (i == p.quads[2][0]) ScreenQuad(layout, c, 2, whole);
                else if (i == p.quads[3][0]) ScreenQuad(layout, c, 3, whole);
                else {
                    DrawWorld(c, whole, height, span.seq);
                    auto& k = kept_[kept_count_ - 1];
                    if (i < p.color) {
                        if (!layout.lighting(state_, &k.state, k.banks, false)) ReplayError("validated light changed");
                    } else if (i < p.effects) {
                        if (state_.ps && !layout.coordinates(state_, state_.ps->info, k.banks, p.scratch.dst_base))
                            ReplayError("validated material changed");
                    } else if (!layout.effect(state_, k.banks, p.scratch.dst_base, p.depth.dst_base, BothTiles(c) ? -1 : 0))
                        ReplayError("validated world effect changed");
                }
                continue;
            }
            DrawKept(false);
            State local = state_;
            if (local.tile_target) {
                // Preflight guarantees no intervening work between depth and the first
                // scratch copy. The shadow strip must finish before the second copy.
                if (c.op == Op::Resolve && c.resolve.source == 0) {
                    LocalizeTiledState(local, whole);
                    if (i != p.lit[0]) {
                        inner_->ResolvePair(local, p.depth, p.scratch);
                        continue;
                    }
                    inner_->Resolve(local, p.scratch);
                    local.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
                    local.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(whole.rect.x2) | height << 16;
                    inner_->Clear(local, 1, black, 0, 0, &whole.rect);
                }
            } else {
                local.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
                local.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(half.x2) | uint32_t(half.y2) << 16;
                if (c.op == Op::Clear) inner_->Clear(local, c.flags, c.color, c.z, c.stencil, &half);
                else {
                    const bool pair = i + 1 < p.color && AdjacentLightResolves(c, *span.tile_commands[i + 1]);
                    if (pair) ran_banks_.Apply(*span.tile_commands[++i], state_);
                    auto r = span.tile_commands[i]->resolve;
                    r.rect = half;
                    r.dst_height = half.y2;
                    const auto flags = std::exchange(r.clear, 0u);
                    if (pair) {
                        auto depth = c.resolve;
                        depth.rect = half;
                        depth.dst_height = half.y2;
                        inner_->ResolvePair(local, depth, r);
                    } else inner_->Resolve(local, r);
                    if (flags) inner_->Clear(local, flags, r.clear_color, r.clear_z, r.clear_stencil, &half);
                }
            }
        }
        DrawKept(false);
    }

    void RenderWorld(Command& span, const WorldLayout& layout, const WorldPlan& p) {
        const auto& cmds = span.tile_commands;
        const ReplayTile whole = MakeReplayTile({0, 0, layout.upper.x2, layout.lower.y2});
        const uint32_t height = whole.rect.y2;
        if (!p.local_reason) inner_->WorldScratch(WorldPhase::Combined, p.scratch.dst_base, 0);
        const Command& clear = *cmds[0];
        ran_banks_.Apply(clear, state_);
        State main = state_;
        LocalizeTiledState(main, whole);
        inner_->Clear(main, clear.flags, clear.color, clear.z, clear.stencil, &whole.rect);
        if (p.local_reason || !WorldAhead(span, 1, p.normal_end, whole)) {
            for (size_t i = 1; i < p.normal_end; ++i) {
                Command& c = *cmds[i];
                ran_banks_.Apply(c, state_);
                DrawWorld(c, whole, height, span.seq);
            }
        }
        DrawKept(false);
        if (!p.local_reason) CombinedScreen(span, layout, p, whole);
        else {
            inner_->Resolve(main, p.depth);
            LocalScreen(span, layout, p, whole);
        }
        inner_->WorldScratch(WorldPhase::Original, 0, 0);
        for (size_t i = p.output; i < cmds.size(); ++i) ran_banks_.Apply(*cmds[i], state_);
        main = state_;
        LocalizeTiledState(main, whole);
        if (!p.local_reason) inner_->ResolvePair(main, p.final_depth, p.final_color);
        else {
            inner_->Resolve(main, p.final_depth);
            inner_->Resolve(main, p.final_color);
        }
        const auto& end = cmds.back()->resolve;
        main.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
        main.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(whole.rect.x2) | height << 16;
        inner_->Clear(main, end.clear, end.clear_color, end.clear_z, end.clear_stencil, &whole.rect);
    }

    void LocalScreen(Command& span, const WorldLayout& layout, const WorldPlan& p, const ReplayTile& whole) {
        const auto& cmds = span.tile_commands;
        const uint32_t height = whole.rect.y2;
        State main = state_;
        // The lower tile wins in the four overlapping rows, as it does on the final guest resolve.
        // Both local textures still sample the entire guard band.
        const ReplayTile regions[2] = {{{0,0,layout.upper.x2,layout.lower.y1},0,0}, {layout.lower,0,0}};
        auto phase = [&](unsigned t) {
            inner_->WorldScratch(t ? WorldPhase::Lower : WorldPhase::Upper, p.scratch.dst_base,
                                 uint32_t(span.tiles[t].y1));
        };
        auto apply = [&](size_t i) -> Command& {
            Command& c = *cmds[i];
            ran_banks_.Apply(c, state_);
            return c;
        };
        // The guest interleaves tile selectors. Restore only the CPU delta decoder at the
        // small bridge, never the GPU attachments. Composite both shadows before downsampling.
        Banks baseline = ran_banks_;
        State base_state = state_;
        for (int lit = 0; lit < 2; ++lit) {
            for (unsigned t = 0; t < 2; ++t) {
                phase(t);
                ran_banks_ = baseline;
                state_ = base_state;
                const ReplayTile tile = MakeReplayTile(span.tiles[t]);
                for (size_t i = p.normal_end; i < p.color; ++i) {
                    Command& c = apply(i);
                    if (!TileSelected(state_.tile_select, t) || (i >= p.lit[t]) != bool(lit)) continue;
                    if (c.op == Op::Draw) {
                        DrawWorld(c, regions[t], height, span.seq);
                        continue;
                    }
                    DrawKept(false);
                    State local = state_;
                    LocalizeTiledState(local, tile);
                    if (c.op == Op::Clear) {
                        Rect rect = c.rect;
                        if (state_.tile_target) rect = LocalizeTileRect(rect, tile);
                        inner_->Clear(local, c.flags, c.color, c.z, c.stencil, c.has_rect ? &rect : nullptr);
                        continue;
                    }
                    auto r = c.resolve;
                    if (state_.tile_target && r.source == 4) continue; // full depth is already available
                    const uint32_t flags = std::exchange(r.clear, 0u);
                    if (state_.tile_target) {
                        ClipResolveToTiles(r, tile.rect);
                        main = state_;
                        LocalizeTiledState(main, whole);
                        inner_->Resolve(main, r);
                        r.rect = LocalizeTileRect(r.rect, tile);
                    } else inner_->Resolve(local, r);
                    if (flags) {
                        // Keep the tile-local D24FS8 reinterpretation. Its primary color clear is deferred.
                        local.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
                        local.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(r.rect.x2) | uint32_t(r.rect.y2) << 16;
                        inner_->Clear(local, flags, r.clear_color, r.clear_z, r.clear_stencil, &r.rect);
                    }
                }
                DrawKept(false);
            }
        }
        inner_->WorldScratch(WorldPhase::Full, p.scratch.dst_base, 0);
        inner_->Resolve(main, p.scratch);
        const float zero[4]{};
        main.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
        main.regs[kPaScWindowScissorBr - kRegFirst] = uint32_t(whole.rect.x2) | height << 16;
        inner_->Clear(main, 1, zero, 0, 0, &whole.rect);
        for (size_t i = p.color; i < p.effects; ++i)
            DrawWorld(apply(i), whole, height, span.seq, &layout, p.scratch.dst_base);
        DrawKept(false);

        baseline = ran_banks_;
        base_state = state_;
        for (unsigned t = 0; t < 2; ++t) {
            phase(t);
            ran_banks_ = baseline;
            state_ = base_state;
            for (size_t i = p.effects; i < p.output; ++i) {
                Command& c = apply(i);
                if (TileSelected(state_.tile_select, t)) DrawWorld(c, regions[t], height, span.seq);
            }
            DrawKept(false);
        }
    }

    bool TryWorld(Command& span) {
        const auto* layout = inner_->WorldPath();
        if (!layout || span.tiles.size() != 2 || span.tile_commands.size() < kBatchDraws) return false;
        WorldPlan plan;
        size_t at = 0;
        if (auto* reason = PlanWorld(span, *layout, plan, at)) {
            if (++world_fallbacks_ <= 3 || world_fallbacks_ % 300 == 0) {
                const auto& c = *span.tile_commands[std::min(at, span.tile_commands.size() - 1)];
                LOGR("Full-height world fallback #%llu: %s at %zu/%zu %s select=%x target=%u "
                     "cuts=%zu,%zu,%zu,%zu dst=%ux%u @%d,%d clear=%x ps=%016llx",
                     (unsigned long long)world_fallbacks_, reason, at, span.tile_commands.size(), OpName(c.op),
                     c.state.tile_select, unsigned(c.state.tile_target), plan.normal_end, plan.color, plan.effects, plan.output,
                     c.resolve.dst_pitch, c.resolve.dst_height, c.resolve.dst_x, c.resolve.dst_y, c.resolve.clear,
                     (unsigned long long)(c.op == Op::Draw && c.state.ps ? c.state.ps->hash : 0));
            }
            return false;
        }
        // The local-lighting fallback needs separate scratch views and lower-tile VPOS.
        // Only D3D12 implements those. Reject the entire span before the first clear.
        if (plan.local_reason && renderer_ != app::Renderer::D3D12) return false;
        if (kept_.size() < kBatchDraws) kept_.resize(kBatchDraws);
        RenderWorld(span, *layout, plan);
        const auto normals = plan.normal_end - 1, colors = plan.effects - plan.color;
        if (!plan.local_reason) {
            if (++combined_frames_ == 1 || combined_frames_ % 300 == 0)
                LOGR("Combined full-screen #%llu: normals=%zu materials=%zu effects=%zu skipped=%zu local=%llu fallbacks=%llu",
                     (unsigned long long)combined_frames_, normals, colors, plan.skipped_suffix,
                     normals + colors + plan.skipped_suffix, (unsigned long long)world_frames_, (unsigned long long)world_fallbacks_);
            return true;
        }
        if (full_screen_world_ && (world_frames_ < 3 || world_frames_ % 300 == 0)) {
            const auto& c = *span.tile_commands[plan.rejected];
            LOGR("Full-screen local fallback: %s at %zu select=%x count=%u vs=%016llx ps=%016llx",
                 plan.local_reason, plan.rejected, c.state.tile_select, c.draw.count,
                 (unsigned long long)(c.state.vs ? c.state.vs->hash : 0),
                 (unsigned long long)(c.state.ps ? c.state.ps->hash : 0));
        }
        if (++world_frames_ == 1 || world_frames_ % 300 == 0)
            LOGR("Full-height world #%llu: normal=%zu material=%zu skipped=%zu local_suffix=%zu fallbacks=%llu",
                 (unsigned long long)world_frames_, normals, colors, normals + colors, plan.output - plan.effects,
                 (unsigned long long)world_fallbacks_);
        return true;
    }


    void ExecuteTiling(Command& span) {
        if (full_height_world_ && !span.early && !tile_shadow_ &&
            !tile_borrow_ && !inner_->CanLayerDepthNormal() && TryWorld(span)) return;
        const Banks baseline = ran_banks_;
        const State baseline_state = state_;
        const bool early = span.early && span.early->submitted;
        // The clear already has a unique sequence before the parent is sealed.
        // Both tiles must use the same immutable geometry identity.
        const uint64_t parent = early ? span.tile_commands.front()->seq : span.seq;
        if (early) {
            const auto& head = *span.early;
            const auto elapsed = head.completed - head.started;
            const auto lead = std::clamp(head.sealed - head.started, EarlyTile::Clock::duration::zero(), elapsed);
            early_overlap_ += lead;
            early_total_ += elapsed;
            if (++early_count_ == 120) {
                LOGR("Early upper tile: groups=120 average_us=%.1f before_seal_us=%.1f",
                     std::chrono::duration<double, std::micro>(early_total_).count() / early_count_,
                     std::chrono::duration<double, std::micro>(early_overlap_).count() / early_count_);
                early_count_ = 0;
                early_overlap_ = early_total_ = {};
            }
        }
        const bool gather = inner_->BatchesDraws();
        const bool allow_shared = !early && !tile_shadow_ && !tile_borrow_ && inner_->CanLayerDepthNormal();
        const size_t max_draws = gather && !allow_shared && !tile_shadow_ && !tile_borrow_ &&
            span.tile_commands.size() > kBatchDraws && inner_->BatchesAdjacentTiles() ? 2 * kBatchDraws : kBatchDraws;
        if (kept_.size() < max_draws) kept_.resize(max_draws);
        const bool ahead = gather && !allow_shared && !early_tile_ && !span.early && !tile_shadow_ && !tile_borrow_ &&
            max_draws == kBatchDraws && span.tile_commands.size() > kBatchDraws && CanPrepareAhead();
        if (allow_shared && !span.tile_commands.empty()) {
            const Command& first = *span.tile_commands.front();
            if (first.op != Op::Clear || !TileSelected(first.state.tile_select, 0))
                NoteSharedTile("no leading upper clear", 0, first);
        }
        size_t shared_draws = 0;
        size_t decoded = 0;
        bool use_shared_slice = false;
        int tile_index = -1;
        // Stable command indices, independent of batch cuts, predicates and lookahead.
        // Allocate once, before any worker can retain pointers. Oversized spans use ordinary slots.
        const bool retain = retain_tile_banks_ && renderer_ == app::Renderer::D3D12 && gather && !early &&
            !allow_shared && !tile_shadow_ && !tile_borrow_ && span.tiles.size() == 2 && span.tile_commands.size() > kBatchDraws &&
            span.tile_commands.size() <= kRetainedCommands;
        if (retain && !tile_banks_) {
            try { tile_banks_ = std::make_unique<TileDrawBanks[]>(kRetainedCommands); }
            catch (const std::bad_alloc&) { retain_tile_banks_ = false; }
        }
        auto keep_draw = [&](size_t index, Command& c, const State& state, const ReplayTile* tile) {
            TileDrawBanks* banks = retain && tile_banks_ && TileSelected(c.state.tile_select, 1 - tile_index)
                ? &tile_banks_[index] : nullptr;
            Keep(c, state, tile, banks, tile_index == 1);
        };
        VisitTiledCommands(span.tiles, span.tile_commands.size(),
            [&](size_t i) {
                const Command& c = *span.tile_commands[i];
                return c.op == Op::CpuRead ? 0u : c.state.tile_select;
            },
            [&](const ReplayTile&) {
                ++tile_index;
                DrawKept(false);
                decoded = 0;
                use_shared_slice = false;
                ran_banks_ = baseline;
                state_ = baseline_state;
            },
            [&](size_t i, const ReplayTile& tile, bool selected) {
                Command& c = *span.tile_commands[i];
                if (c.op == Op::CpuRead) {
                    // A CPU lock is not predicated and carries no register banks.
                    // Re-registering at the same stream position for each tile is
                    // idempotent metadata; subsequent resolves perform the reads.
                    DrawKept(false);
                    inner_->Copy(c.copy);
                    return;
                }
                // Bank deltas are sequential even when predication skips the command.
                if (i >= decoded) ran_banks_.Apply(c, state_);
                if (early && tile_index == 0 && i <= kBatchDraws) return;
                if (!selected) return;
                if (use_shared_slice && i > 0 && i <= shared_draws) return;
                if (c.op == Op::Draw) {
                    CheckTileShadow(c, tile_index);
                    c.draw.vertex_parent = share_vertex_uploads_ && c.segmented ? parent : 0;
                    // PassSignals can advance while workers run. Stamp even predecoded draws here.
                    c.draw.fences = fences_.load(std::memory_order_acquire);
                    if (i < decoded) return;
                    if (gather && kept_count_ < max_draws) {
                        keep_draw(i, c, state_, &tile);
                        return;
                    }
                }
                // A full batch still validates the next draw before flushing the preceding draws.
                State local = state_;
                if (!LocalizeTiledState(local, tile)) ReplayError("window offset outside signed 15-bit range");
                if (c.op == Op::Draw) {
                    if (ahead) {
                        // Swap storage, never move a retained State or its bank pointers under workers.
                        auto current = KeptSource();
                        recording_.swap(kept_);
                        kept_count_ = 0;
                        auto prepare = [&] {
                            keep_draw(i, c, local, nullptr);
                            decoded = i + 1;
                            while (kept_count_ < kBatchDraws && decoded < span.tile_commands.size()) {
                                Command& next = *span.tile_commands[decoded];
                                if (next.op != Op::Draw || !TileSelected(next.state.tile_select, tile_index)) break;
                                ran_banks_.Apply(next, state_);
                                keep_draw(decoded, next, state_, &tile);
                                ++decoded;
                            }
                        };
                        inner_->DrawBatchAhead(kBatchDraws, current, std::ref(prepare));
                    } else if (gather) {
                        if (kept_count_ == max_draws) DrawKept(false);
                        keep_draw(i, c, local, nullptr);
                    } else {
                        inner_->Draw(local, c.draw);
                    }
                    return;
                }
                DrawKept(false);
                if (c.op == Op::Clear) {
                    Rect rect = c.rect;
                    if (c.has_rect && local.tile_target) rect = LocalizeTileRect(rect, tile);
                    inner_->Clear(local, c.flags, c.color, c.z, c.stencil, c.has_rect ? &rect : nullptr);
                    if (allow_shared && i == 0) {
                        if (tile_index == 0) {
                            shared_draws = BeginSharedTileDraws(span, c);
                            use_shared_slice = shared_draws != 0;
                        } else if (shared_draws) {
                            // The upper suffix may have replaced the normal tile attachments. A failed restore
                            // leaves the original lower clear in place and all its queued draws available.
                            use_shared_slice = inner_->RestoreLayeredDepthNormal(state_);
                            if (!use_shared_slice) NoteSharedTile("lower restore fallback", shared_draws, c);
                        }
                    }
                } else if (c.op == Op::Resolve) {
                    ResolveArgs r = c.resolve;
                    if (!LocalizeTiledResolve(r, local.tile_target, tile)) return;
                    const uint32_t clear = r.clear;
                    r.clear = 0;
                    inner_->Resolve(local, r);
                    if (clear) {
                        // The copy's clear applies to its source region and bound depth, independent of draw scissor.
                        local.regs[kPaScWindowScissorTl - kRegFirst] = 0x80000000u;
                        local.regs[kPaScWindowScissorBr - kRegFirst] =
                            uint32_t(std::max(r.rect.x2, 0)) | uint32_t(std::max(r.rect.y2, 0)) << 16;
                        inner_->Clear(local, clear, r.clear_color, r.clear_z, r.clear_stencil, &r.rect);
                    }
                } else {
                    ReplayError(OpName(c.op));
                }
            });
        DrawKept(false);
        if (shared_draws) inner_->EndLayeredDepthNormal();
        for (auto& c : span.tile_commands) c->shadow.reset();
    }

    // the renderer's result of a poll, kept for the title unless the query began again since
    void Answer(const Command& c) {
        uint32_t samples = 0;
        bool done = inner_->QueryResult(c.query, samples);
        uint32_t slot = c.query % kQuerySlots;
        std::lock_guard lock(queue_lock_);
        if (ended_[slot] != c.ended) return;
        polled_[slot] = kNotEnded;
        if (!done) return;
        answered_[slot] = c.ended;
        answers_[slot] = samples + carried_[slot];
    }

    static void AddCounts(QueryCounts& to, const QueryCounts& from) {
        to.zpass += from.zpass;
        to.zfail += from.zfail;
        to.stencil_fail += from.stencil_fail;
        to.total += from.total;
    }

    void AnswerExtended(const Command& c) {
        QueryCounts counts{};
        QueryStatus status = inner_->QueryResultExtended(c.query, counts);
        std::lock_guard lock(queue_lock_);
        auto it = extended_.find(c.query);
        if (it == extended_.end() || it->second.ended != c.ended) return;
        auto& q = it->second;
        q.polled = 0;
        if (q.carried_status != QueryStatus::Ready) status = q.carried_status;
        if (status == QueryStatus::Pending) return;
        if (status == QueryStatus::Ready) AddCounts(counts, q.carried);
        q.answered = c.ended;
        q.answer = counts;
        q.status = status;
    }

    // one lock per batch: the last one finished, the next one taken
    void Run() {
        std::vector<std::unique_ptr<Command>> batch;
        bool gather = inner_->BatchesDraws();
        uint64_t next_report = 300;
        for (;;) {
            {
                std::unique_lock lock(queue_lock_);
                Retire(batch, kFreePayloadBudget - (payload_blocks_ ? PayloadBlocks::kBudget : 0));
                {
                    hitch::Timer idle{hitch::Idle};
                    ready_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                }
                if (queue_.empty()) return;
                Take(batch, gather);
            }
            if (payload_blocks_ && presents_ >= next_report) {
                const auto stats = payload_blocks_->Read();
                next_report = presents_ + 1200;
                LOGR("Draw storage: hits=%zu misses=%zu retained=%zu dropped=%zu",
                     stats.hits, stats.misses, stats.retained, stats.dropped);
            }
            // draws in a row go to the renderer together, the rest in order between them
            for (std::unique_ptr<Command>& c : batch) {
                if (c->op == Op::Draw && gather && kept_count_ < kBatchDraws) {
                    if (c->banks) ran_banks_.Apply(*c, state_);
                    c->draw.fences = fences_.load(std::memory_order_acquire);
                    Keep(*c, state_);
                    continue;
                }
                DrawKept();
                Execute(*c);
                if (c->op != Op::EarlyTile) ran_.store(c->seq, std::memory_order_release);
                gather = inner_->BatchesDraws();
            }
            DrawKept();
            gather = inner_->BatchesDraws();
        }
    }

    // under queue_lock_; a present ends the batch, the title waits on it; with gather draws in a row run on past
    // kRunBatch
    void Take(std::vector<std::unique_ptr<Command>>& batch, bool gather) {
        reading_ = 0;
        auto more = [&] {
            if (queue_.empty()) return false;
            if (batch.size() < kRunBatch) return true;
            return gather && batch.size() < kBatchDraws && queue_.front()->op == Op::Draw;
        };
        while (more()) {
            std::unique_ptr<Command>& c = batch.emplace_back(std::move(queue_.front()));
            queue_.pop_front();
            // A parent is published as run only after all tiles and DrawBatch
            // workers finish. Shadow checks also hold a source lease until then.
            if (ReadsGuest(*c)) reading_ = c->seq;
            if (c->op == Op::Present) break;
        }
    }

    // under queue_lock_
    void Retire(std::vector<std::unique_ptr<Command>>& batch, size_t payload_budget = kFreePayloadBudget) {
        auto recycle = [&](auto& c) {
            c->shadow.reset();
            if (c->tiled_changes) {
                c->tiled_changes = nullptr;
                c->change_count = 0;
            }
            // A returned Command must not retain either a usable slice extent
            // or pointers into a parent that is about to be rewound.
            const bool returned = payload_blocks_ && c->data.ReturnBlock(*payload_blocks_);
            if (returned || c->data.IsSlice() || c->segmented) {
                c->data.ClearSlice();
                c->draw.indices = nullptr;
                c->draw.streams = nullptr;
                c->streams.clear();
            }
            c->segmented = false;
            c->span_arena = nullptr;
            c->actor_attributes = 0;
            c->fence_arena.reset();
            if (c->in_array) {
                // No private payload allocations in the idle array. The
                // parent owns its index bytes until the entire list retires.
                c->data.Reset();
                c->draw.indices = nullptr;
                c->draw.streams = nullptr;
                c->streams.clear();
                c.release();
                return;
            }
            // Render workers have finished with these bytes. Keep cheap reuse,
            // but do not spread historical large captures across the whole pool.
            if (free_payload_bytes_ >= payload_budget || c->data.capacity() > payload_budget - free_payload_bytes_) {
                const size_t capacity = c->data.capacity();
                c->data.Reset();
                if (capture_diagnostics_ && capacity) {
                    ++capture_trimmed_payloads_;
                    capture_trimmed_bytes_ += capacity;
                }
            }
            free_.push_back(std::unique_ptr<Command>(c.release()));
            free_payload_bytes_ += free_.back()->data.capacity();
        };
        for (std::unique_ptr<Command>& c : batch) {
            if (c->op == Op::Present) {
                presents_++;
                presented_.notify_all();
            }
            c->early.reset();
            for (auto& child : c->tile_commands) recycle(child);
            if (!c->tile_commands.empty()) {
                c->tile_commands.clear();
                // Keep up to four ordinary replay buffers (1 MiB total on x64).
                // Unusually large lists retain the existing per-command lifetime.
                if (c->tile_commands.capacity() <= 32768) {
                    for (auto& list : free_tile_lists_)
                        if (list.capacity() < c->tile_commands.capacity()) list.swap(c->tile_commands);
                }
            }
            c->tiles.clear();
            c->change_arena.reset();
            if (c->capture_arena) {
                if (c->capture_accounted) {
                    --arena_active_count_;
                    arena_active_bytes_ -= c->capture_arena->Used();
                    arena_active_capacity_ -= c->capture_arena->Capacity();
                    c->capture_accounted = false;
                }
                capture_arena_pool_.Retire(std::move(c->capture_arena));
            }
            recycle(c);
        }
        batch.clear();
    }

    std::unique_ptr<Backend> inner_;
    app::Renderer renderer_;  // inner_'s
    app::SelectVertexCapture select_vertex_capture_;
    uint32_t width_ = 0;      // the title's back buffer, for a renderer started later
    uint32_t height_ = 0;
    Banks recorded_banks_;  // as the title last recorded them
    Banks ran_banks_;       // as the render thread last ran them, for state_
    State state_;           // the command running
    GammaRamp gamma_{};      // last applied display ramp, restored after renderer replacement
    bool has_gamma_ = false;
    // draws in a row kept with their state for DrawBatch, each its own banks as kBankAt lays them out past regs
    struct Kept {
        State state;
        alignas(64) uint8_t banks[kBankTotal - kRegBytes];
        const State* prepared = nullptr;
        const DrawArgs* draw = nullptr;
        RegisterCoverage coverage;
    };
    const bool sparse_kept_fetch_ = enabled("XEX_SPARSE_KEPT_FETCH", true);
    static constexpr size_t kRetainedCommands = 8192;
    bool retain_tile_banks_ = false;
    bool full_height_world_ = false;
    bool full_screen_world_ = false;
    uint64_t combined_frames_ = 0;
    uint64_t world_frames_ = 0, world_fallbacks_ = 0;
    std::unique_ptr<TileDrawBanks[]> tile_banks_;
    std::vector<Kept> kept_ = std::vector<Kept>(kBatchDraws);
    std::vector<Kept> recording_;
    bool ahead_failed_ = false;
    size_t kept_count_ = 0;
    uint64_t kept_last_ = 0;  // seq of the last kept draw
    std::thread thread_;
    std::mutex queue_lock_;  // the rest below
    std::condition_variable ready_;
    std::condition_variable presented_;
    std::deque<std::unique_ptr<Command>> queue_;
    std::vector<std::unique_ptr<Command>> free_;
    size_t free_payload_bytes_ = 0;  // queue_lock_; counts only free_ data capacities
    std::unique_ptr<PayloadBlocks> payload_blocks_;
    std::array<decltype(Command::tile_commands), 4> free_tile_lists_;  // queue_lock_, empty storage only
    TiledChangePool change_pool_;
    CaptureArenaPool capture_arena_pool_;  // queue_lock_; independent of Command LIFO
    size_t arena_active_count_ = 0, arena_active_bytes_ = 0, arena_active_capacity_ = 0;  // queue_lock_
    uint64_t capture_trimmed_payloads_ = 0, capture_trimmed_bytes_ = 0;  // queue_lock_; renderer writes, producer takes
    // recording's own, outside the lock: the caller records from one thread at a time
    std::vector<std::unique_ptr<Command>> spare_;
    std::vector<std::unique_ptr<Command>> pending_;  // recorded, not queued yet
    bool share_actor_streams_ = false;
    std::unique_ptr<Command> tiling_capture_;  // owned draw/clear/resolve stream, queued only at EndTiling
    bool early_tile_ = false;
    unsigned early_count_ = 0;
    EarlyTile::Clock::duration early_total_{}, early_overlap_{};
    std::unique_ptr<DrawCopyDiagnostics> capture_diagnostics_;  // opt-in, producer only; never supplies draw data
    std::unique_ptr<CaptureContentProbe> capture_content_;  // pending parent only; invalidated before publication
    std::unique_ptr<CaptureSpanCache> capture_spans_;  // pending producer lookup only; parent arena owns all retained bytes
    std::unique_ptr<CaptureSpanCache> fence_spans_;  // separate generations from tile capture
#ifdef _WIN32
    GeometryCompare geometry_compare_;
    bool portable_watch_ = false;
#endif
    bool reuse_fence_spans_ = false;
    bool drain_fence_draws_ = false;
    uint64_t drain_calls_ = 0, drain_draws_ = 0, drain_ns_ = 0;
    bool credit_fence_hits_ = false;
    std::chrono::steady_clock::time_point capture_window_{};
    uint64_t capture_frames_ = 0;
    bool capture_arena_enabled_ = false;
    bool share_vertex_uploads_ = false;
    bool compare_vertex_uploads_ = false;
    uint64_t comparison_frames_ = 0;
    bool reuse_containment_ = false, compare_containment_ = false;
    bool compare_span_bytes_ = false, wide_span_bytes_ = false, compare_geometry_ = false;
    uint64_t span_compare_frames_ = 0, span_compare_ordinal_ = 0;
    std::chrono::steady_clock::time_point span_compare_since_{};
    uint64_t containment_frames_ = 0;  // producer presents; mode applies to the next parent at Begin
    uint64_t arena_slices_ = 0, arena_bytes_ = 0, arena_allocations_ = 0, arena_fallbacks_ = 0;  // producer only
    bool tile_borrow_ = false, tile_shadow_ = false, tile_measure_ = false;
    const char* shared_tile_reports_[10] = {};  // at most ten distinct trial outcomes per renderer wrapper
    std::chrono::steady_clock::time_point tile_window_{};
    uint64_t tile_frames_ = 0, tile_forced_ = 0, tile_borrowed_ = 0, tile_owned_bytes_ = 0, tile_detached_ = 0;
    uint64_t detach_bytes_ = 0, detach_max_bytes_ = 0, detach_unknown_ = 0, detach_ns_ = 0, detach_max_ns_ = 0;
    uint64_t detach_uncached_bytes_ = 0;
    uint64_t detach_largest_fallback_ = 0, detach_fallback_shader_ = 0;
    bool detach_fallback_attempted_ = false;
    uint64_t detach_refined_draws_ = 0, detach_refined_original_ = 0, detach_refined_actual_ = 0;
    struct {
        uint64_t count = 0, max_draws = 0, longest_ns = 0;
        DetachProgress longest;
    } walks_;
    uint64_t tile_shadow_sequence_ = 0;
    std::atomic<uint64_t> tile_present_generation_{0};  // diagnostic producer boundary only, never gates rendering
    std::atomic<size_t> tile_shadow_budget_{kTileShadowWindowBytes};
    std::atomic<uint64_t> tile_shadow_checks_{0}, tile_shadow_bytes_{0}, tile_shadow_changed_{0},
                          tile_shadow_unreadable_{0}, tile_shadow_skips_{0}, tile_shadow_errors_{0};
    uint64_t recorded_ = 0;
    uint64_t ended_[kQuerySlots] = {};  // the command that ends each query
    uint64_t answered_[kQuerySlots];    // the EndQuery each answer is for
    uint32_t answers_[kQuerySlots] = {};
    uint64_t polled_[kQuerySlots];  // the EndQuery a queued poll asks about
    bool open_[kQuerySlots] = {};       // begun, not ended
    uint32_t queries_[kQuerySlots] = {};  // the title's number, by slot
    uint32_t carried_[kQuerySlots] = {};  // samples a renderer swapped out counted before the query ended
    struct ExtendedQuery {
        uint64_t ended = 0, answered = 0, polled = 0;
        bool open = false;
        QueryCounts answer{}, carried{};
        QueryStatus status = QueryStatus::Pending;
        QueryStatus carried_status = QueryStatus::Ready;
    };
    // Full logical IDs: an outstanding extended query must not alias a modulo slot.
    std::unordered_map<uint32_t, ExtendedQuery> extended_;
    std::atomic<uint64_t> ran_{0};
    std::atomic<uint64_t> fences_{0};  // passed, by either thread
    uint64_t queued_presents_ = 0;
    uint64_t presents_ = 0;
    uint32_t* signal_where_ = nullptr;  // the last Signal's
    uint32_t signal_value_ = 0;
    uint64_t reading_ = 0;  // the last command of the running batch that reads the title's buffers
    bool stop_ = false;
};

}  // namespace

app::Renderer ActiveRenderer() { return active_renderer.load(std::memory_order_acquire); }

std::unique_ptr<Backend> Threaded(app::Renderer renderer, bool reuse_tiled_vertices, app::SelectVertexCapture select_vertex_capture) {
    return std::make_unique<ThreadedBackend>(Renderer(renderer), reuse_tiled_vertices, select_vertex_capture);
}

}  // namespace gpu
