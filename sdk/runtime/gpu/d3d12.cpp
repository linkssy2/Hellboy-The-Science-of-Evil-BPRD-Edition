#include "gpu/backend.h"
#include "gpu/alpha_test.h"
#include "gpu/presentation.h"
#include "gpu/ui_textures.h"
#include "gpu/ui_art.h"
#include "gpu/resolve_shader.h"
#include "gpu/compiler.h"
#include "gpu/ext.h"
#include "gpu/frame_pacing.h"
#include "gpu/latency.h"
#include "gpu/occlusion_queries.h"
#include "gpu/resolve_geometry.h"
#include "gpu/tiling_replay.h"
#include "gpu/readback_texels.h"
#include "gpu/shaders.h"
#include "gpu/stacked_texture.h"
#include "gpu/batch_timing.h"
#include "gpu/batch_vertex_copies.h"
#include "gpu/serial_timing.h"
#include "gpu/parent_upload_probe.h"
#include "gpu/sparse_upload_probe.h"
#include "gpu/sparse_upload_observers.h"
#include "gpu/sparse_upload_lifetime.h"
#include "gpu/texture_sharpness.h"
#include "gpu/contained_upload.h"
#include "gpu/mapped_captures.h"
#include "gpu/packed_vertex_fetch.h"
#include "gpu/pipeline_cache_writer.h"
#include "gpu/ready_upload_chunks.h"
#include "gpu/upload_growth.h"
#include "gpu/variant_warmup.h"
#include "gpu/texturedumper.h"
#include "gpu/xenos_format.h"

#include <dxgi1_6.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "app/app.h"
#include "backends/imgui_impl_dx12.h"
#include "backends/imgui_impl_win32.h"
#include "core/diag.h"
#include "core/hitch_timing.h"
#include "core/log.h"
#include "imgui.h"
#include "kernel/memory.h"

namespace gpu {
namespace {

// a translation of the title's microcode for one set of options
struct Variant {
    ShaderInfo info;
    std::vector<uint8_t> dxil;
    uint64_t key = 0;  // of the DXIL, so a cached pipeline of other DXIL never matches
    std::atomic<bool> building{false};  // compiling on a build thread; dxil and key are read once it is done
    const Shader* source = nullptr;
    ShaderOptions opt;
};

// the variants this renderer built for a shader
struct DxilShader final : ShaderHost {
    std::unordered_multimap<uint64_t, std::unique_ptr<Variant>> variants;
    // Several live guest objects may use the same immutable archive entry.
    std::shared_ptr<const Shader> prepared;
};

DxilShader& Host(const Shader* s) { return static_cast<DxilShader&>(*s->host[size_t(ShaderTarget::Dxil)]); }

using Microsoft::WRL::ComPtr;

// what anti latency waits on: the frame fence
class FenceWaiter final : public latency::FrameFence {
public:
    explicit FenceWaiter(ComPtr<ID3D12Fence> fence)
        : fence_(std::move(fence)), event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}
    ~FenceWaiter() override { CloseHandle(event_); }
    void Wait(uint64_t value) override {
        if (fence_->GetCompletedValue() < value && SUCCEEDED(fence_->SetEventOnCompletion(value, event_))) {
            WaitForSingleObject(event_, INFINITE);
        }
    }

private:
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_;
};

constexpr int kFrames = 3;  // frames in flight, one more queued than the GPU runs
constexpr uint64_t kUploadSize = 96ull << 20;  // per frame, more chunks while a frame needs them
constexpr uint64_t kDrawUploads = 16ull << 20;  // a draw's indices, vertices and constants, at most
static_assert(kUploadSize >= kDrawUploads);  // serial descriptor recycling returns to the first upload chunk
constexpr uint64_t kTexelChunk = 32ull << 20;  // texture data per frame, more chunks while a burst lasts
constexpr uint32_t kViewsPerFrame = 1u << 18;
constexpr uint32_t kLanes = 8;  // the render thread's and seven that record batches of draws (DrawBatch)
// Default partition. The expanded city pool rebalances it at device startup.
constexpr uint32_t kRenderLaneViews = kViewsPerFrame / 2;
constexpr uint32_t kBatchLaneViews = (kViewsPerFrame - kRenderLaneViews) / (kLanes - 1);
// a batch lane's upload ring chunks; above kDrawUploads, the room each draw makes, or every draw takes a new one
constexpr uint64_t kLaneChunk = kDrawUploads * 2;
constexpr size_t kLaneDraws = 64;  // fewest draws a lane takes; smaller batches stay on the render thread
constexpr uint32_t kSamplerCount = kSamplerHeapSlots;
constexpr uint32_t kSamplerHeaps = 8;  // a full heap is used again once the GPU is past its draws
constexpr uint32_t kRtvCount = 1024;
constexpr uint32_t kDsvCount = 256;
constexpr uint32_t kQueryCount = kQuerySlots;
constexpr uint32_t kVsTextures = 16;
constexpr uint32_t kPsTextures = 32;
constexpr uint32_t kDrawViews = 1 + 2 * kVsTextures + kPsTextures;  // conservative per-attempt table room
static_assert(kRenderLaneViews >= kDrawViews && kBatchLaneViews >= kDrawViews);
constexpr uint32_t kTextureViews = 16384;  // made views kept for copying, started over when full
// Per draw, shared by shader selection and binding. A translated variant may use a different fetch order.
struct TextureWords {
    uint32_t data[kPsTextures][6];
    uint8_t slots[kPsTextures];
    uint32_t count;
    bool Matches(const ShaderInfo& info, uint32_t used) const {
        if (used > count) return false;
        for (uint32_t i = 0; i < used; ++i)
            if (slots[i] != info.textures[i].fetch) return false;
        return true;
    }
};
constexpr uint32_t kConstBytes = 256 * 16;
constexpr uint32_t kCbAlign = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
constexpr uint32_t kEdramTiles = 2048;
constexpr uint32_t kTileRows = 16;  // samples per EDRAM tile column
constexpr DXGI_FORMAT kSwapFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr uint32_t kNullRtv = kRtvCount + kFrames;  // a target slot between bound ones, written nowhere
constexpr DXGI_FORMAT kNullRtvFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

enum : uint32_t {
    kRootVsConsts,
    kRootPsConsts,
    kRootFlow,
    kRootDraw,
    kRootFetch,
    kRootVsViews,
    kRootPsViews,
    kRootVsSamplers,
    kRootPsSamplers,
    kRootSamplerHeap,  // the whole sampler heap, for translated shaders
    kRootVertices,  // bounded raw buffer, independent of the vertex textures
    kRootCount,
};

uint32_t Bits(uint32_t v, uint32_t at, uint32_t n) { return v >> at & ((1u << n) - 1); }
int32_t SignedBits(uint32_t v, uint32_t at, uint32_t n) { return int32_t(Bits(v, at, n) << (32 - n)) >> (32 - n); }

uint32_t Be32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}

// GPU addresses are physical, read through the 4 KB page window
const uint8_t* Guest(uint32_t address) { return mem::Base() + mem::VirtualFromPhysical(address); }

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = bytes;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return d;
}

D3D12_RESOURCE_DESC TextureDesc(DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t depth = 1, uint32_t mips = 1,
                                bool volume = false) {
    D3D12_RESOURCE_DESC d{};
    d.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = std::max(w, 1u);
    d.Height = std::max(h, 1u);
    d.DepthOrArraySize = UINT16(std::max(depth, 1u));
    d.MipLevels = UINT16(std::max(mips, 1u));
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    return d;
}

// render target formats (RB_COLOR_INFO), held in the closest host format with at least their range
DXGI_FORMAT ColorFormat(uint32_t f) {
    switch (f) {
        case 0: return DXGI_FORMAT_R8G8B8A8_UNORM;
        case 1: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        case 2:
        case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
        case 4:
        case 6: return DXGI_FORMAT_R16G16_FLOAT;
        case 14: return DXGI_FORMAT_R32_FLOAT;
        case 15: return DXGI_FORMAT_R32G32_FLOAT;
        default: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
}
DXGI_FORMAT ColorResourceFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_TYPELESS : ColorFormat(f); }
DXGI_FORMAT ColorReadFormat(uint32_t f) { return f <= 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : ColorFormat(f); }
bool WideColor(uint32_t f) { return f == 5 || f == 7 || f == 15; }

// D3D12 compare functions are the console's plus one; depth is stored reversed
D3D12_COMPARISON_FUNC Compare(uint32_t f) { return D3D12_COMPARISON_FUNC(f + 1); }
D3D12_COMPARISON_FUNC ReversedCompare(uint32_t f) {
    static const uint8_t kSwap[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return Compare(kSwap[f & 7]);
}

D3D12_BLEND BlendFactor(uint32_t f, bool alpha) {
    switch (f) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 4: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 5: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 6: return D3D12_BLEND_SRC_ALPHA;
        case 7: return D3D12_BLEND_INV_SRC_ALPHA;
        case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 10: return D3D12_BLEND_DEST_ALPHA;
        case 11: return D3D12_BLEND_INV_DEST_ALPHA;
        case 12:
        case 14: return D3D12_BLEND_BLEND_FACTOR;
        case 13:
        case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
        case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
        default: return D3D12_BLEND_ONE;
    }
}

D3D12_BLEND_OP BlendOp(uint32_t f) {
    switch (f) {
        case 1: return D3D12_BLEND_OP_SUBTRACT;
        case 2: return D3D12_BLEND_OP_MIN;
        case 3: return D3D12_BLEND_OP_MAX;
        case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
        default: return D3D12_BLEND_OP_ADD;
    }
}

D3D12_TEXTURE_ADDRESS_MODE AddressMode(uint32_t clamp) {
    switch (clamp) {
        case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3:
        case 5:
        case 7: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        case 6: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}

// a resource a texture view shows, read in the shader resource state
struct Shown {
    ID3D12Resource* res;
    D3D12_RESOURCE_STATES* state;
};

// what a texture fetch constant points at, uploaded once per change of its guest bytes
struct Texture {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COPY_DEST;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t levels = 1;
    uint64_t hash = 0;
    uint64_t checked = ~0ull;  // present it was last hashed in
    uint8_t flags = 0;         // Extension::Decoded's
    // the guest bytes it covers, hashed ahead for the present in hashed_for
    xenos::TextureFetch guest;
    std::vector<xenos::Level> guest_levels;
    uint64_t next_hash = 0;
    uint64_t hashed_for = ~0ull;
    std::atomic<uint32_t> next_state = 0;  // HashState of next_hash
    // checks the bytes held; once watched, the write counts of its pages then and the write count it last saw
    uint32_t stable = 0;
    bool watched = false;
    uint64_t write_sum = 0;
    uint64_t writes_seen = 0;
    uint64_t virtual_epoch = 0; // all virtual levels protected before the last synchronous hash
    // the key the texture pack and the dumps know the bytes by, the texturedumper::Generation it was taken at, and
    // the pack image drawn in place of the guest's
    uint64_t pack_key = 0;
    uint32_t pack_gen = 0;
    uint32_t pack_variant = 0;
    bool hd_ui = false;
    std::shared_ptr<UiArt> ui_job;
    Texture* swap = nullptr;
};

// who hashes a texture ahead: a pool thread or, when it is wanted first, the render thread
enum HashState : uint32_t { kHashWaiting, kHashTaken, kHashDone };
void TakeHash(Texture& tex);

// a resolve's copy, read in place of the guest texture at its address
struct Resolved {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;  // title texels
    uint32_t height = 0;
    uint32_t view = 0;  // RTV slot
    float scale = 1;    // host texels per title texel
    uint32_t faces = 1;  // 6 for a cube, a slice each
    int32_t copied = -1;  // the guest format a D3DX copy wrote, which block compressed fetches may read
    uint64_t revision = 0;  // every write, including reuse of an older resource
};
struct StackedResolved { Resolved texture; StackedStamp stamp; };

constexpr uint32_t kReadSlots = 4;  // copies of one texture on their way back: frames in flight plus one

// a texture the title's CPU reads: each resolve to it copied back and written to guest memory once the GPU finished
// it, as the console's resolve lands in RAM
struct CpuRead {
    uint32_t fetch[6] = {};  // from its lock, host order
    ComPtr<ID3D12Resource> buffer[kReadSlots];
    uint64_t fence[kReadSlots] = {};  // the submission each copy lands in, 0 once written
    ReadbackCopy copy[kReadSlots];
    uint32_t next = 0;
    bool traced = false;
    bool rejected = false;
};

// everything a pipeline depends on beyond the root signature
struct PipelineKey {
    uint64_t vs = 0;
    uint64_t ps = 0;
    uint32_t rt_formats[4] = {};
    uint32_t ds_format = 0;
    uint32_t samples = 1;
    uint32_t blend[4] = {};
    uint32_t color_mask = 0;
    uint32_t color_control = 0;
    uint32_t depth_control = 0;
    uint32_t stencil = 0;  // read and write masks
    uint32_t su_mode = 0;
    float poly_offset[2] = {};
    uint32_t topology = 0;
    uint32_t strip_cut = 0;
    uint32_t unused = 0;  // no padding: the key is hashed and compared as bytes
};

// cache/pipelines.bin: the header, then per pipeline its record, the shaders' DXIL and the driver's blob
constexpr uint32_t kLegacyPipelineCacheMagic = 0x32505358;
constexpr uint32_t kPipelineCacheMagic = 0x33505358;  // separate bounded raw-vertex table
struct PipelineRecord {
    PipelineKey key;
    uint32_t vs_size = 0;
    uint32_t ps_size = 0;
    uint32_t blob_size = 0;
    uint32_t unused = 0;  // no padding: written as bytes
};

// a pipeline read from the cache, pointing into the file's bytes
struct CachedPipeline {
    PipelineKey key;
    D3D12_SHADER_BYTECODE vs{};
    D3D12_SHADER_BYTECODE ps{};
    D3D12_CACHED_PIPELINE_STATE blob{};
};

// a pipeline for a build thread to make, handed back with what it made
struct BuiltPipeline {
    PipelineKey key;
    D3D12_SHADER_BYTECODE vs{};
    D3D12_SHADER_BYTECODE ps{};
    ComPtr<ID3D12PipelineState> pso;
};


struct UploadChunk {
    ComPtr<ID3D12Resource> res;
    uint8_t* map = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;  // fixed for the lifetime of this committed buffer
    uint64_t size = 0;
    uint64_t used = 0;
    uint32_t idle = 0;  // the ring's turns since a frame last reached it
    bool mapped_for_read = false;
};

// a chunk the ring stopped reaching stays this many turns: making one again zeroes it and maps it, milliseconds
constexpr uint32_t kChunkIdleTurns = 600;

struct UploadChunks {
    std::vector<UploadChunk> list;
    size_t at = 0;  // the chunk in use
    UploadGrowth growth;
};

void CountUploadCapacity(const UploadChunks& chunks, uint64_t& bytes, uint64_t& count) {
    for (const UploadChunk& chunk : chunks.list) {
        if (!chunk.res) continue;
        bytes += chunk.size;
        ++count;
    }
}

struct Frame {
    ComPtr<ID3D12CommandAllocator> alloc;
    UploadChunks texels;  // apart from the lanes' rings, as a draw's vertex view covers one ring chunk
    uint64_t fence = 0;
    std::vector<ComPtr<ID3D12Resource>> garbage;
    std::vector<uint32_t> retired_ui_slots;
};

// a draw's render targets as OMSetRenderTargets takes them, 0 for none
struct TargetViews {
    SIZE_T rtv[4] = {};
    SIZE_T dsv = 0;
};

struct Alloc {
    ID3D12Resource* res;
    uint64_t offset;
    uint8_t* cpu;
    D3D12_GPU_VIRTUAL_ADDRESS gpu;
};

// Uses the same zeroed UPLOAD resource and persistent mapping as the foreground ring.
std::optional<UploadChunk> TryOrdinaryChunk(ID3D12Device* dev, uint64_t size) {
    UploadChunk chunk;
    chunk.size = size;
    const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_UPLOAD};
    const auto desc = BufferDesc(size);
    if (FAILED(dev->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&chunk.res))) || !chunk.res ||
        FAILED(chunk.res->Map(0, nullptr, reinterpret_cast<void**>(&chunk.map))) || !chunk.map) return {};
    chunk.gpu = chunk.res->GetGPUVirtualAddress();
    chunk.mapped_for_read = true;
    return chunk;
}

std::unique_ptr<ReadyUploadChunks<UploadChunk>> CreateReadyUploadPool(ComPtr<ID3D12Device> device, uint64_t bytes,
                                                                     size_t capacity) {
    return std::make_unique<ReadyUploadChunks<UploadChunk>>([device = std::move(device), bytes]() {
        MEMORYSTATUSEX memory{};
        memory.dwLength = sizeof(memory);
        if (!GlobalMemoryStatusEx(&memory) ||
            std::min(memory.ullAvailPageFile, memory.ullAvailPhys) < (512ull << 20) + bytes) {
            LOGR("D3D12: stopped speculative upload allocation under memory pressure");
            return std::optional<UploadChunk>{};
        }
        auto chunk = TryOrdinaryChunk(device.Get(), bytes);
        if (!chunk) LOGR("D3D12: ready upload replenishment stopped after a resource allocation or map failure");
        return chunk;
    }, capacity);
}

UploadChunk MakeChunk(ID3D12Device* dev, uint64_t size) {
    UploadChunk c;
    c.size = size;
    D3D12_RESOURCE_DESC bd = BufferDesc(size);
    static const bool write_back = [] {
        const char* value = std::getenv("XEX_UPLOAD_WRITE_BACK");
        return value && std::strcmp(value, "1") == 0;
    }();
    if (write_back) {
        // Experimental system-memory uploads retain the same append-only GPU fence lifetime.
        D3D12_HEAP_PROPERTIES cached{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                                    D3D12_MEMORY_POOL_L0, 1, 1};
        HRESULT result = dev->CreateCommittedResource(&cached, D3D12_HEAP_FLAG_NONE, &bd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&c.res));
        const D3D12_RANGE no_reads{0, 0};
        if (SUCCEEDED(result)) result = c.res->Map(0, &no_reads, reinterpret_cast<void**>(&c.map));
        if (SUCCEEDED(result) && c.map) {
            c.gpu = c.res->GetGPUVirtualAddress();
            static std::atomic_flag selected = ATOMIC_FLAG_INIT;
            if (!selected.test_and_set(std::memory_order_relaxed))
                LOGR("D3D12: experimental cached system-memory upload heaps enabled");
            return c;
        }
        c.res.Reset();
        c.map = nullptr;
        static std::atomic_flag reported = ATOMIC_FLAG_INIT;
        if (!reported.test_and_set(std::memory_order_relaxed))
            LOGR("D3D12: cached system-memory upload unavailable (%08X); using ordinary upload heaps", unsigned(result));
    }
    if (auto chunk = TryOrdinaryChunk(dev, size)) return std::move(*chunk);
    throw std::bad_alloc();
}

bool FitsUpload(const UploadChunks& chunks, uint64_t size, uint64_t align, uint64_t& offset) {
    if (chunks.at >= chunks.list.size()) return false;
    const UploadChunk& c = chunks.list[chunks.at];
    offset = (c.used + align - 1) & ~(align - 1);
    return offset >= c.used && offset <= c.size && size <= c.size - offset;
}

// where size bytes fit in the chunk in use, moving on to the next chunk or a new one
uint64_t Room(ID3D12Device* dev, UploadChunks& chunks, uint64_t size, uint64_t align, uint64_t chunk_size,
              ReadyUploadChunks<UploadChunk>* ready = nullptr, ReadyUploadChunks<UploadChunk>* ready_serial = nullptr) {
    for (; chunks.at < chunks.list.size(); chunks.at++) {
        uint64_t offset;
        if (FitsUpload(chunks, size, align, offset)) return offset;
    }
    const uint64_t bytes = std::max(size, chunk_size);
    auto* pool = bytes == kLaneChunk ? ready : bytes == kUploadSize ? ready_serial : nullptr;
    if (pool) {
        if (auto chunk = pool->TryTake()) {
            chunks.list.push_back(std::move(*chunk));
            return 0;
        }
    }
    if (diag::Perf()) {
        const auto start = std::chrono::steady_clock::now();
        UploadChunk chunk = MakeChunk(dev, bytes);
        const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
        chunks.growth.Record(bytes, uint64_t(ns));
        chunks.list.push_back(std::move(chunk));
    } else {
        chunks.list.push_back(MakeChunk(dev, bytes));
    }
    return 0;
}

Alloc Take(UploadChunks& chunks, uint64_t offset, uint64_t size) {
    UploadChunk& c = chunks.list[chunks.at];
    c.used = offset + size;
    return {c.res.Get(), offset, c.map + offset, c.gpu + offset};
}

// once the frame's GPU work is done; chunks it did not reach last time go
void Recycle(UploadChunks& chunks, SparseUploadLifetime* lifetime = nullptr) {
    if (chunks.list.empty()) return;
    for (size_t i = 0; i < chunks.list.size(); i++) {
        UploadChunk& c = chunks.list[i];
        c.idle = i <= chunks.at ? 0 : c.idle + 1;
        c.used = 0;
    }
    while (chunks.list.size() > chunks.at + 1 && chunks.list.back().idle > kChunkIdleTurns) {
        if (lifetime) lifetime->DestroyRetired(chunks.list.back().res.Get());
        hitch::Timer release{hitch::UploadRelease};
        chunks.list.pop_back();
    }
    chunks.at = 0;
}

// the vertex bytes: a whole ring chunk, raw
D3D12_SHADER_RESOURCE_VIEW_DESC RawView(uint64_t bytes) {
    D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
    raw.Format = DXGI_FORMAT_R32_TYPELESS;
    raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    raw.Buffer.NumElements = UINT(bytes / 4);
    raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    return raw;
}

constexpr size_t kRawVertexTables = 64;
struct RawVertexTable {
    ID3D12Resource* resource = nullptr;
    uint64_t bytes = 0;
    uint32_t table = 0;
};

// Fenced draws read guest memory the title leaves alone until a fence past them passes, so what a fenced draw
// uploaded is used again by later ones until a fence passes or the upload ring starts over (an epoch)
constexpr size_t kKeptUploads = 4096;  // a power of two

struct KeptVertices {
    const uint8_t* data = nullptr;
    uint64_t first = 0;
    uint64_t end = 0;
    uint64_t epoch = 0;
    uint64_t offset = 0;  // in the upload ring
    // a stream read at computed indices is copied to the end of its buffer, so draws starting further in share it
    const uint8_t* tail = nullptr;
    // a big one stays kept past passing fences while its watched pages go unwritten
    const ID3D12Resource* chunk = nullptr;
    uint64_t frame = 0;
    bool watched = false;
    uint32_t pa = 0;
    uint32_t bytes = 0;
    uint64_t write_sum = 0;
    uint64_t writes_seen = 0;
    uint32_t rewrites = 0;  // times in a row the title wrote it between draws: past kRewritesWatched no longer watched
};

constexpr uint64_t kWatchedStream = 256 << 10;
constexpr uint32_t kRewritesWatched = 4;

// nothing wrote the kept stream's pages since its copy
bool Unwritten(KeptVertices& k) {
    if (!k.watched) return false;
    uint64_t writes = mem::Writes();
    if (writes == k.writes_seen) return true;
    if (mem::WriteSum(k.pa, k.bytes) != k.write_sum) {
        k.watched = false;
        k.rewrites++;
        return false;
    }
    k.writes_seen = writes;
    return true;
}

// counts before protection, the copy after: a write landing between them is in the copy
void WatchKept(KeptVertices& k, const uint8_t* bytes, uint64_t size) {
    uint32_t va = uint32_t(bytes - mem::Base());
    if (!mem::InPhysical(va)) return;
    k.pa = va & (mem::kPhysicalSize - 1);
    k.bytes = uint32_t(size);
    k.writes_seen = mem::Writes();
    k.write_sum = mem::WriteSum(k.pa, k.bytes);
    k.watched = mem::Watch(k.pa, k.bytes);
}

struct KeptIndices {
    const uint8_t* data = nullptr;
    uint32_t count = 0;
    uint64_t format = 0;
    uint64_t epoch = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint32_t min = 0;
    uint32_t max = 0;
};

// Separate from guest-memory caches: these bytes belong to one immutable queued command.
// Storage rollover/recycle and the bound raw buffer must match; guest fences cannot change owned bytes.
struct SnapshotVertices {
    uint64_t id = 0;
    const uint8_t* data = nullptr;
    uint64_t first = 0, end = 0, epoch = 0;
    const ID3D12Resource* chunk = nullptr;
    uint64_t offset = 0;
};
struct SnapshotIndices {
    uint64_t id = 0;
    const uint8_t* data = nullptr;
    uint32_t count = 0;
    uint64_t format = 0;
    uint64_t epoch = 0;
    const ID3D12Resource* chunk = nullptr;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    uint32_t min = 0, max = 0;
};
struct SnapshotStats {
    uint64_t calls[2] = {}, hits[2] = {}, bytes[2] = {};  // direct indices, unique vertex streams
    uint64_t misses[2][4] = {};  // empty, occupied other key, exact key/stale epoch, exact key/wrong chunk
};

// A snapshot owns both its bytes and StreamFetch metadata until every replay finishes. Never use a borrowed
// pointer as its identity. Keeping the pointer values here is only an additional equality check, not ownership.
struct DrawUploadKey {
    uint64_t snapshot = 0, shader = 0;
    const ShaderInfo* info = nullptr;
    const uint8_t* indices = nullptr;
    const StreamFetch* streams = nullptr;
    uint32_t prim = 0, count = 0, start = 0;
    uint64_t index_format = 0;
    int32_t base_vertex = 0;
    bool operator==(const DrawUploadKey&) const = default;
};

constexpr uint64_t kNativeStrip16 = 1ull << 33;
uint64_t IndexFormatKey(const DrawArgs& a, bool native16) {
    return uint64_t(a.index32) | uint64_t(a.index_endian) << 1 | (native16 ? kNativeStrip16 : 0);
}

bool NativeStrip16(bool enabled, const State& s, const DrawArgs& a) {
    // A disabled strip cut must still expose the widened all-ones vertex ID to the shader.
    return enabled && a.indices && !a.index32 && a.count && a.count <= UINT32_MAX / 4 &&
           (a.prim == kPrimLineStrip || a.prim == kPrimTriangleStrip) && (s.Reg(kPaSuScModeCntl) & (1u << 21));
}

DrawUploadKey UploadKey(const DrawArgs& a, const ShaderInfo& info, uint64_t shader, bool native16 = false) {
    return {a.snapshot, shader, &info, a.indices, a.streams, a.prim, a.count, a.start,
            IndexFormatKey(a, native16), a.base_vertex};
}

struct TileFloats {
    const Shader* shader = nullptr;  // original immutable shader owns the float read mask
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
};
uint32_t FloatUploadBytes(const uint64_t (&read)[2]) {
    if (!(read[0] | read[1])) return 32;
    const uint32_t end = read[1] ? 128 - std::countl_zero(read[1]) : 64 - std::countl_zero(read[0]);
    return end * 32;
}
struct DrawUpload {
    DrawUploadKey key;
    uint64_t generation = 0;
    ID3D12Resource* vertices = nullptr;
    uint64_t vertex_size = 0, vertex_bytes = 0;
    D3D12_INDEX_BUFFER_VIEW indices{};
    D3D12_PRIMITIVE_TOPOLOGY topology{};
    uint32_t count = 0, min = 0, max = 0;
    D3D12_GPU_VIRTUAL_ADDRESS fetch = 0;
    TileFloats floats[2]{};
};
// Diagnostic sidecar for a real whole-draw cache entry. A published GPU constant address
// can belong to another lane. Capture its validated CPU-side constants before joining.
struct LifetimeFetches {
    static constexpr size_t kLimit = 16;
    std::array<VertexFetchConstant, kLimit> data{};
    size_t count = 0;
    uint64_t generation = 0;
    void Save(std::span<const VertexFetchConstant> constants, uint64_t gen) {
        generation = gen;
        count = constants.size();
        if (count <= kLimit) std::copy(constants.begin(), constants.end(), data.begin());
    }
};
constexpr size_t kDrawUploadEntries = 16384;
constexpr size_t kDrawUploadWays = 4;
constexpr size_t kDrawUploadSets = kDrawUploadEntries / kDrawUploadWays;
constexpr size_t kPendingDrawUploads = 512;
struct LifetimeRecording {
    SparseUploadLifetime tracker;
    std::array<SparseLifetimeLane, kLanes> events{};
    std::array<std::array<LifetimeFetches, kPendingDrawUploads>, kLanes> pending{};
    std::array<LifetimeFetches, kDrawUploadEntries> published{};
    std::array<uint64_t, kLanes> whole_hits{}, reported_hits{};
    std::array<uint64_t, kLanes> exact_reads{}, bucket_reads{}, broad_reads{}, exact_replays{};
    uint64_t first_present = 0, retirements = 0;
    bool births = true;
};
static_assert(std::has_single_bit(kDrawUploadEntries) && std::has_single_bit(kDrawUploadWays) &&
              kDrawUploadWays <= kDrawUploadEntries);

// First way of a set. Four colliding snapshots can coexist without expanding the table.
size_t DrawUploadSlot(const DrawUploadKey& key) {
    uint64_t h = (key.snapshot ^ key.shader) * 0x9E3779B97F4A7C15ull;
    return size_t(h ^ (h >> 32)) & (kDrawUploadEntries - kDrawUploadWays);
}

// Only used when publishing a finished upload. All chunks are append-only until RecycleLanes invalidates the
// shared cache; a normal RingRoom advance does not overwrite or destroy the earlier chunks.
bool ContainsUpload(const UploadChunks& ring, uint64_t address, uint64_t bytes) {
    if (!address || !bytes) return false;
    for (const UploadChunk& chunk : ring.list) {
        const uint64_t base = chunk.gpu;
        if (address >= base && bytes <= chunk.used && address - base <= chunk.used - bytes) return true;
    }
    return false;
}

struct ComputedCopyBytes {
    uint64_t fenced = 0, parent = 0, snapshot = 0, other = 0, largest = 0;

    void Add(const ComputedCopyBytes& source) {
        fenced += source.fenced;
        parent += source.parent;
        snapshot += source.snapshot;
        other += source.other;
        largest = std::max(largest, source.largest);
    }
};

struct LanePerf {
    uint64_t copied[2] = {}, anywhere_bytes = 0;
    uint64_t strip16_uploads = 0, strip16_bytes = 0;
    ComputedCopyBytes computed;
    uint64_t ring_rolls = 0, fence_epochs = 0, recycles = 0, tail_bytes = 0;
    uint64_t jobs = 0, draws = 0, successful_draws = 0;
    double record_ms = 0;
    uint64_t shared_calls = 0, shared_hits = 0, shared_bytes[2] = {};
    uint64_t contained_hits = 0, contained_bytes = 0;
    uint64_t lane_lookups = 0, lane_hits = 0, lane_saved = 0;
    uint64_t shared_published = 0, shared_replaced = 0;
    uint64_t shared_misses[2] = {};  // a vacant/stale way exists, or every way holds another live key
    uint64_t table_allocations[3] = {};  // VS textures, PS textures, bounded raw buffer
};

void CollectLanePerf(LanePerf& total, LanePerf& lane) {
    for (size_t i = 0; i < 2; ++i) total.copied[i] += lane.copied[i];
    total.anywhere_bytes += lane.anywhere_bytes;
    total.strip16_uploads += lane.strip16_uploads;
    total.strip16_bytes += lane.strip16_bytes;
    total.computed.Add(lane.computed);
    total.ring_rolls += lane.ring_rolls;
    total.fence_epochs += lane.fence_epochs;
    total.recycles += lane.recycles;
    total.tail_bytes += lane.tail_bytes;
    total.jobs += lane.jobs;
    total.draws += lane.draws;
    total.successful_draws += lane.successful_draws;
    total.record_ms += lane.record_ms;
    total.shared_calls += lane.shared_calls;
    total.shared_hits += lane.shared_hits;
    total.contained_hits += lane.contained_hits;
    total.contained_bytes += lane.contained_bytes;
    total.lane_lookups += lane.lane_lookups;
    total.lane_hits += lane.lane_hits;
    total.lane_saved += lane.lane_saved;
    total.shared_published += lane.shared_published;
    total.shared_replaced += lane.shared_replaced;
    for (size_t i = 0; i < 2; ++i) total.shared_misses[i] += lane.shared_misses[i];
    for (size_t i = 0; i < 2; ++i) total.shared_bytes[i] += lane.shared_bytes[i];
    for (size_t i = 0; i < 3; ++i) total.table_allocations[i] += lane.table_allocations[i];
    lane = {};
}

size_t KeptSlot(const void* data, uint64_t a, uint64_t b) {
    uint64_t h = (uint64_t(reinterpret_cast<uintptr_t>(data)) + a * 31 + b) * 0x9E3779B97F4A7C15ull;
    return size_t(h >> 52) & (kKeptUploads - 1);
}

struct Query {
    uint64_t fence = 0;  // submission the result is resolved in, 0 while recording
    bool open = false;
};

// Separate from guest occlusion queries. A frame slot is reused only after its resolved pair is read.
struct GpuTimingSlot {
    uint64_t fence = 0;
    uint64_t hitch_frame = 0;
    bool open = false;
};

// Context::Blit: taps per axis averaged, colour times mul, sRGB encoded when asked
const char* kBlitHlsl = R"(
cbuffer P : register(b1) { float4 uvrect; float4 opts; };
Texture2D<float4> img : register(t0);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 blit(O i) : SV_Target {
    int n = max(int(opts.z), 1);
    float2 px = fwidth(i.uv);
    float4 c = 0;
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    float3 l = saturate(c.rgb);
    if (opts.x > 0) c.rgb = lerp(1.055 * pow(l, 1 / 2.4) - 0.055, l * 12.92, step(l, 0.0031308));
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

uint64_t ResolvedKey(uint32_t base, uint64_t key) { return uint64_t(base) | key << 32; }

// Owned by one recording lane; the render thread collects only after the batch pool has joined.
struct UploadSample {
    uint64_t calls = 0, samples = 0;
    double ms = 0;
    uint32_t phase = 0;
};
struct SampleUpload {
    UploadSample* sample = nullptr;
    std::chrono::steady_clock::time_point start;
    explicit SampleUpload(UploadSample& value) {
        if (!diag::Perf()) return;
        ++value.calls;
        if ((value.phase++ & 63) != 0) return;
        sample = &value;
        start = std::chrono::steady_clock::now();
    }
    ~SampleUpload() {
        if (!sample) return;
        sample->ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        ++sample->samples;
    }
};
void CollectUploadSample(UploadSample& total, UploadSample& lane) {
    total.calls += std::exchange(lane.calls, 0);
    total.samples += std::exchange(lane.samples, 0);
    total.ms += std::exchange(lane.ms, 0);
    // Retain phase so short frames do not repeatedly select only the first draw.
}

struct SparseUploadLane {
    static constexpr uint32_t kVisitsPerFrame = 32768;
    uint32_t frame_visits = 0;
    uint64_t hits = 0, hit_bytes = 0, misses = 0, miss_bytes = 0;
    uint64_t outside_limits = 0, over_budget = 0, invalid = 0;
    uint64_t scanned = 0, scanned_bytes = 0, unmarked_chunks = 0, kept_runs = 0;

    void Observe(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max, uint64_t first,
                 uint64_t end, bool native_restart, uint64_t offset, bool uploaded) {
        if (!SparseUploadProbe::Eligible(a, vs, min, max, first, end, native_restart)) return;
        const uint64_t bytes = end - first;
        if (!uploaded) {
            ++hits;
            hit_bytes += bytes;
            return;
        }
        ++misses;
        miss_bytes += bytes;
        if (bytes < 4096 || bytes > SparseUploadProbe::kMaxBytes || a.count > SparseUploadProbe::kMaxIndices) {
            ++outside_limits;
            return;
        }
        if (a.count > kVisitsPerFrame - frame_visits) {
            ++over_budget;
            return;
        }
        frame_visits += a.count;
        const auto result = SparseUploadProbe::Measure(a, min, max, first, end, offset);
        if (!result.valid) {
            ++invalid;
            return;
        }
        ++scanned;
        scanned_bytes += bytes;
        unmarked_chunks += result.unmarked_chunks;
        kept_runs += result.runs;
    }
};

// A worker owns its ring until its batch joins. Only already-identical destination bytes may stay unwritten.
struct SparseWriteLane {
    static constexpr uint32_t kBlocksPerPresent = 256;
    bool full_survey = false;
    uint32_t visits = 0, blocks = 0, draw_ordinal = 0;
    uint64_t misses = 0, miss_bytes = 0, analyzed = 0, analyzed_bytes = 0;
    uint64_t holes = 0, checked = 0, skipped = 0, limits = 0, unsampled = 0, budget = 0, invalid = 0;

    bool Copy(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max, uint64_t first, uint64_t end,
              bool native_restart, uint64_t offset, uint8_t* destination, const uint8_t* source, uint64_t& omitted,
              SparseUploadObservers* observers, const void* resource) {
        if (!SparseUploadProbe::Eligible(a, vs, min, max, first, end, native_restart)) return false;
        ++misses;
        const uint64_t bytes = end - first;
        miss_bytes += bytes;
        if (bytes < 4096 || bytes > SparseUploadProbe::kMaxBytes || a.count > SparseUploadProbe::kMaxIndices) {
            ++limits;
            return false;
        }
        if (!full_survey && (draw_ordinal++ & 3) != 0) {
            ++unsampled;
            return false;
        }
        if (a.count > SparseUploadLane::kVisitsPerFrame - visits || (!full_survey && blocks >= kBlocksPerPresent)) {
            ++budget;
            return false;
        }
        visits += a.count;
        const auto result = SparseUploadProbe::CopyExactHoles(a, min, max, first, end, offset,
                destination, source, full_survey ? UINT32_MAX : std::min(4u, kBlocksPerPresent - blocks));
        if (!result.valid) {
            ++invalid;
            return false;
        }
        ++analyzed;
        analyzed_bytes += bytes;
        holes += result.hole_bytes;
        blocks += result.compared_blocks;
        checked += uint64_t(result.compared_blocks) * 256;
        skipped += result.skipped_bytes;
        omitted = result.skipped_bytes;
        if (observers) observers->AddHoles(resource, result.hole_bytes);
        return true;
    }
};

struct SparseWriteSurvey {
    std::array<SparseWriteLane, kLanes> writes{};
    std::array<SparseUploadObservers, kLanes> observers{};
    SparseUploadObservers::Report totals{};
    uint32_t segments = 0;

    // At a joined ring recycle or the end of the survey, physical byte ownership may change.
    // Count a resource once per observed segment, even when another lane bound its descriptor.
    void FinishObserverSegment() {
        std::array<const SparseUploadObservers*, kLanes> tables{};
        for (size_t i = 0; i < observers.size(); ++i) tables[i] = &observers[i];
        const auto s = SparseUploadObservers::Summarize(tables);
        if (!s.binds && !s.hole_bytes && !s.overflow && !s.interrupted) return;
        totals.complete = (segments == 0 || totals.complete) && s.complete;
        ++segments;
        totals.overflow |= s.overflow;
        totals.interrupted |= s.interrupted;
        totals.binds += s.binds;
        totals.unbounded_binds += s.unbounded_binds;
        totals.hole_bytes += s.hole_bytes;
        if (totals.complete) {
            totals.candidate_resources += s.candidate_resources;
            totals.unbounded_resources += s.unbounded_resources;
            totals.on_unbounded_bytes += s.on_unbounded_bytes;
            totals.without_unbounded_bytes += s.without_unbounded_bytes;
        } else {
            totals.candidate_resources = totals.unbounded_resources = 0;
            totals.on_unbounded_bytes = totals.without_unbounded_bytes = 0;
        }
        for (auto& lane : observers) lane = {};
    }
};

void ReportSparseWrites(const char* label, std::array<SparseWriteLane, kLanes>& workers, uint64_t present,
                        uint32_t frames, bool on) {
    auto sum = [&](uint64_t SparseWriteLane::*field) {
        uint64_t value = 0;
        for (auto& worker : workers) value += std::exchange(worker.*field, 0);
        return value;
    };
    const uint64_t bytes = sum(&SparseWriteLane::miss_bytes);
    const uint64_t omitted = sum(&SparseWriteLane::skipped);
    LOGR("%s present=%llu frames=%u epoch=%llu enabled=%u miss_ranges=%llu miss_bytes=%llu "
         "outside_limits=%llu unsampled=%llu over_budget=%llu invalid=%llu analyzed=%llu analyzed_bytes=%llu "
         "hole_bytes=%llu checked_bytes=%llu equal_blocks=%llu omitted_bytes=%llu written_bytes=%llu",
         label, (unsigned long long)present, frames, (unsigned long long)((present - 1) / 240), unsigned(on),
         sum(&SparseWriteLane::misses), (unsigned long long)bytes, sum(&SparseWriteLane::limits),
         sum(&SparseWriteLane::unsampled), sum(&SparseWriteLane::budget), sum(&SparseWriteLane::invalid),
         sum(&SparseWriteLane::analyzed), sum(&SparseWriteLane::analyzed_bytes), sum(&SparseWriteLane::holes),
         sum(&SparseWriteLane::checked), (unsigned long long)(omitted / 256), (unsigned long long)omitted,
         (unsigned long long)(bytes - omitted));
}

// XEX_PERF: what one second of frames cost, logged once a second
struct Perf {
    bool measure_contained = false;
    bool measure_lane_vertex = false;
    uint64_t lane_vertex_epoch = 0;
    uint32_t lane_vertex_frames[2] = {};
    uint32_t frames = 0;
    uint32_t draws = 0;
    uint32_t clears = 0;
    uint32_t resolves = 0;
    uint32_t tex_uploads = 0;
    uint64_t tex_bytes = 0;
    uint64_t upload_bytes = 0;
    uint64_t upload_capacity = 0, upload_capacity_peak = 0, upload_chunks = 0, upload_chunks_peak = 0;
    UploadSample uploads[3];  // indices, vertex streams, constants; disjoint scopes
    SnapshotStats snapshots;
    LanePerf lanes[kLanes];
    uint32_t readbacks = 0;
    uint64_t readback_texels = 0;
    double readback_ms = 0;
    uint32_t parallel_batches = 0, small_batches = 0, disabled_batches = 0;
    uint32_t joined_groups = 0, prepare_fallbacks = 0, descriptor_fallbacks = 0;
    uint64_t parallel_draws = 0, small_draws = 0, disabled_draws = 0;
    uint64_t upload_serial_batches = 0, upload_serial_draws = 0;
    uint64_t balanced_batches = 0, balance_view_fallbacks = 0, balance_scope_skips = 0;
    double prepare_ms = 0, record_ms = 0;
    double parallel_submit_ms = 0;
    uint64_t parallel_lists = 0;
    double gpu_span_ms = 0;
    uint32_t gpu_samples = 0, gpu_skipped = 0, gpu_invalid = 0;
    uint32_t shaders = 0;
    uint32_t pipelines = 0;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};
Perf g_perf;
FramePacing g_frame_pacing;

void LogPerf() {
    Perf& p = g_perf;
    p.frames++;
    const auto now = std::chrono::steady_clock::now();
    g_frame_pacing.Observe(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
    double secs = std::chrono::duration<double>(now - p.start).count();
    if (secs < 1) return;
    double n = p.frames;
    constexpr double kMb = 1048576.0;
    LOGR("perf: %.1f fps, %.2f ms/frame | per frame %.0f draws, %.1f resolves, %.1f clears, %.1f texture uploads "
         "%.2f MB, %.2f MB upload ring | %u shaders, %u pipelines made "
         "| per frame %.2f ms CPU readback, %.1f readbacks, %.0f guest texels "
         "| batches/draws per frame %.1f/%.0f parallel, %.1f/%.0f small serial, %.1f/%.0f disabled serial "
         "| parallel batches %.2f ms prepare, %.2f ms record per frame",
         n / secs, secs * 1000 / n, p.draws / n, p.resolves / n, p.clears / n, p.tex_uploads / n,
         p.tex_bytes / n / kMb, p.upload_bytes / n / kMb, p.shaders, p.pipelines,
         p.readback_ms / n, p.readbacks / n, p.readback_texels / n,
         p.parallel_batches / n, p.parallel_draws / n, p.small_batches / n, p.small_draws / n,
         p.disabled_batches / n, p.disabled_draws / n, p.prepare_ms / n, p.record_ms / n);
    LOGR("perf parallel submissions per frame: %.2f queue calls, %.2f command lists, %.3f ms owner close/execute/reset/rebind",
         p.parallel_batches / n, p.parallel_lists / n, p.parallel_submit_ms / n);
    const auto pacing = g_frame_pacing.TakeReport();
    LOGR("perf ordered recording per frame: %.2f joined groups, %.2f preparation fallbacks, %.2f descriptor fallbacks",
         p.joined_groups / n, p.prepare_fallbacks / n, p.descriptor_fallbacks / n);
    LOGR("perf frame completion intervals: %zu samples, p50/p95/p99/max %.3f/%.3f/%.3f/%.3f ms; "
         "over 10.352/16.667/33.333/50 ms %zu/%zu/%zu/%zu; dropped/invalid %zu/%zu (CPU completion cadence, not scanout)",
         pacing.samples, pacing.p50 / 1e6, pacing.p95 / 1e6, pacing.p99 / 1e6, pacing.maximum / 1e6,
         pacing.overGoal, pacing.over60, pacing.over30, pacing.over50ms, pacing.dropped, pacing.invalid);
    // Samples measure CPU-path elapsed time, including any scheduling delay. Summing lanes is not frame wall time.
    LOGR("perf sampled CPU-path estimate (1/64, summed lanes, not frame wall): %.2f ms indices, %.2f ms vertices, "
         "%.2f ms constants per frame | samples/calls %llu/%llu, %llu/%llu, %llu/%llu",
         p.uploads[0].ms * 64 / n, p.uploads[1].ms * 64 / n, p.uploads[2].ms * 64 / n,
         static_cast<unsigned long long>(p.uploads[0].samples), static_cast<unsigned long long>(p.uploads[0].calls),
         static_cast<unsigned long long>(p.uploads[1].samples), static_cast<unsigned long long>(p.uploads[1].calls),
         static_cast<unsigned long long>(p.uploads[2].samples), static_cast<unsigned long long>(p.uploads[2].calls));
    LOGR("perf snapshot reuse per frame: indices %.0f/%.0f hits/attempts, %.2f MB avoided; "
         "vertices %.0f/%.0f hits/attempts, %.2f MB avoided",
         p.snapshots.hits[0] / n, p.snapshots.calls[0] / n, p.snapshots.bytes[0] / n / kMb,
         p.snapshots.hits[1] / n, p.snapshots.calls[1] / n, p.snapshots.bytes[1] / n / kMb);
    LOGR("perf snapshot misses per frame (empty/other-key/stale-epoch/wrong-chunk): indices %.0f/%.0f/%.0f/%.0f; "
         "vertices %.0f/%.0f/%.0f/%.0f",
         p.snapshots.misses[0][0] / n, p.snapshots.misses[0][1] / n, p.snapshots.misses[0][2] / n, p.snapshots.misses[0][3] / n,
         p.snapshots.misses[1][0] / n, p.snapshots.misses[1][1] / n, p.snapshots.misses[1][2] / n, p.snapshots.misses[1][3] / n);
    uint64_t shared_calls = 0, shared_hits = 0, shared_bytes[2] = {}, shared_published = 0, shared_replaced = 0;
    uint64_t shared_misses[2] = {}, table_allocations[3] = {};
    uint64_t contained_hits = 0, contained_bytes = 0;
    uint64_t lane_lookups = 0, lane_hits = 0, lane_saved = 0, vertex_written = 0, index_written = 0;
    ComputedCopyBytes computed;
    uint64_t strip16_uploads = 0, strip16_bytes = 0;
    for (const LanePerf& lane : p.lanes) {
        computed.Add(lane.computed);
        strip16_uploads += lane.strip16_uploads;
        strip16_bytes += lane.strip16_bytes;
        shared_calls += lane.shared_calls;
        contained_hits += lane.contained_hits;
        contained_bytes += lane.contained_bytes;
        lane_lookups += lane.lane_lookups;
        lane_hits += lane.lane_hits;
        lane_saved += lane.lane_saved;
        vertex_written += lane.copied[1];
        index_written += lane.copied[0];
        shared_hits += lane.shared_hits;
        shared_published += lane.shared_published;
        shared_replaced += lane.shared_replaced;
        for (size_t i = 0; i < 2; ++i) shared_misses[i] += lane.shared_misses[i];
        for (size_t i = 0; i < 2; ++i) shared_bytes[i] += lane.shared_bytes[i];
        for (size_t i = 0; i < 3; ++i) table_allocations[i] += lane.table_allocations[i];
    }
    if (strip16_uploads)
        LOGR("perf native R16 index uploads: %llu fresh uploads, %llu original / %llu written / %llu saved bytes (window totals)",
             (unsigned long long)strip16_uploads, (unsigned long long)(2 * strip16_bytes),
             (unsigned long long)strip16_bytes, (unsigned long long)strip16_bytes);
    LOGR("perf computed-index vertex copies per frame (fenced/parent/snapshot-without-parent/other): "
         "%.2f/%.2f/%.2f/%.2f MiB; largest single copy in window %llu bytes",
         computed.fenced / n / kMb, computed.parent / n / kMb, computed.snapshot / n / kMb,
         computed.other / n / kMb, static_cast<unsigned long long>(computed.largest));
    LOGR("perf whole-draw upload reuse per frame: %.0f/%.0f hits/eligible, %.2f MiB indices + %.2f MiB vertices reused; "
         "descriptor-limited serial %.1f batches / %.0f draws",
         shared_hits / n, shared_calls / n, shared_bytes[0] / n / kMb, shared_bytes[1] / n / kMb,
         p.upload_serial_batches / n, p.upload_serial_draws / n);
    LOGR("perf whole-draw cache publication per frame: %.0f publishes, %.0f full-bucket replacements",
         shared_published / n, shared_replaced / n);
    if (p.measure_contained)
        LOGR("perf contained vertex uploads per frame: %.0f hits, %.2f MiB avoided", contained_hits / n,
             contained_bytes / n / kMb);
    if (p.measure_lane_vertex)
        LOGR("perf lane vertex reuse: epoch %llu off/on frames %u/%u, %llu eligible lookups, %llu hits, "
             "%llu avoided bytes, %llu total vertex bytes written, %llu total index bytes written (window totals)",
             (unsigned long long)p.lane_vertex_epoch, p.lane_vertex_frames[0], p.lane_vertex_frames[1],
             (unsigned long long)lane_lookups, (unsigned long long)lane_hits, (unsigned long long)lane_saved,
             (unsigned long long)vertex_written, (unsigned long long)index_written);
    LOGR("perf whole-draw cache lookup misses per frame (vacant-or-stale-way/full-live-set): %.0f/%.0f",
         shared_misses[0] / n, shared_misses[1] / n);
    LOGR("perf descriptor tables per frame: %.0f VS textures, %.0f PS textures, %.0f raw buffers",
         table_allocations[0] / n, table_allocations[1] / n, table_allocations[2] / n);
    LOGR("perf cost-balanced batches per frame: %.1f chosen, %.1f descriptor fallbacks, %.1f scope skips",
         p.balanced_batches / n, p.balance_view_fallbacks / n, p.balance_scope_skips / n);
    // Lane durations include scheduling delay. Lane0 is serial and has no RecordLane jobs.
    char lanes[1536] = {};
    size_t used = 0;
    for (size_t i = 0; i < kLanes; ++i) {
        const auto& l = p.lanes[i];
        int count = std::snprintf(lanes + used, sizeof(lanes) - used,
            "%s%zu:%.0f/%.0f,%.2fms,%.2f/%.2f/%.2fMiB,%.1f/%.1f/%.1f,%.2fMiB",
            i ? " | " : "", i, l.jobs / n, l.draws / n, l.record_ms / n,
            l.copied[0] / n / kMb, l.copied[1] / n / kMb, l.anywhere_bytes / n / kMb,
            l.ring_rolls / n, l.fence_epochs / n, l.recycles / n, l.tail_bytes / n / kMb);
        if (count < 0 || size_t(count) >= sizeof(lanes) - used) break;
        used += size_t(count);
    }
    LOGR("perf lanes per frame [lane:jobs/draws,record wall,index/vertex/anywhere copies,ring/fence/recycle epochs,unused ring tail]: %s", lanes);
    LOGR("perf cached UPLOAD heaps latest/peak: %.2f/%.2f MiB, %llu/%llu chunks (all frame slots and lanes, including texture staging)",
         p.upload_capacity / kMb, p.upload_capacity_peak / kMb,
         static_cast<unsigned long long>(p.upload_chunks), static_cast<unsigned long long>(p.upload_chunks_peak));
    if (p.gpu_samples) {
        LOGR("perf GPU queue span: %.3f ms/completed frame, %u samples, %u skipped, %u invalid "
             "(timestamps; includes inter-submit idle, excludes DXGI Present; not GPU busy time)",
             p.gpu_span_ms / p.gpu_samples, p.gpu_samples, p.gpu_skipped, p.gpu_invalid);
    } else {
        LOGR("perf GPU queue span: unavailable, 0 samples, %u skipped, %u invalid", p.gpu_skipped, p.gpu_invalid);
    }
    auto wait = [n](diag::WaitCounter& counter) {
        return std::array<double, 4>{counter.ns.exchange(0, std::memory_order_relaxed) / n / 1e6,
            counter.calls.exchange(0, std::memory_order_relaxed) / n,
            counter.requested_ns.exchange(0, std::memory_order_relaxed) / n / 1e6,
            counter.late_ns.exchange(0, std::memory_order_relaxed) / n / 1e6};
    };
    const auto pace = wait(diag::host_pace), native = wait(diag::native_delay), queue = wait(diag::present_queue),
               present = wait(diag::dxgi_present), fence = wait(diag::frame_fence);
    LOGR("perf waits per frame ms/calls: pace %.3f/%.2f cap %u requested %.3f late %.3f; "
         "native limiter %.3f/%.2f requested %.3f; queue %.3f/%.2f; DXGI %.3f/%.2f; frame fence %.3f/%.2f",
         pace[0], pace[1], diag::pace_cap.load(std::memory_order_relaxed), pace[2], pace[3],
         native[0], native[1], native[2], queue[0], queue[1], present[0], present[1], fence[0], fence[1]);
    p = Perf{};
}

// BMP: BITMAPFILEHEADER then BITMAPINFOHEADER, 32 bit top down
constexpr uint32_t kBmpHeaderBytes = 54;
constexpr uint32_t kBmpInfoBytes = 40;

void WriteBmp(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra) {
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};
    auto put = [&](int at, uint32_t v) { std::memcpy(hd + at, &v, 4); };
    put(2, kBmpHeaderBytes + uint32_t(bgra.size()));
    put(10, kBmpHeaderBytes);
    put(14, kBmpInfoBytes);
    put(18, w);
    put(22, uint32_t(-int32_t(h)));
    hd[26] = 1;   // planes
    hd[28] = 32;  // bits per pixel
    put(34, uint32_t(bgra.size()));
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(hd), kBmpHeaderBytes);
    f.write(reinterpret_cast<const char*>(bgra.data()), std::streamsize(bgra.size()));
}

// runs a job over an index range on the workers, with the caller (Run) or in the background (Start, then Wait).
// Start wakes a worker per index, up to their count; Wait runs what none took yet and waits only for those awake
class WorkPool {
public:
    WorkPool() {
        uint32_t workers = std::max(1u, std::thread::hardware_concurrency() / 2) - 1;
        for (uint32_t i = 0; i < workers; i++) threads_.emplace_back([this] { Work(); });
    }
    ~WorkPool() {
        {
            std::lock_guard lock(lock_);
            stop_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }

    void Run(size_t count, const std::function<void(size_t)>& job) {
        Start(count, job);
        Wait();
    }
    // job lives until Wait returns
    void Start(size_t count, const std::function<void(size_t)>& job) {
        Wait();
        if (!count) return;
        size_t wake = std::min(count, threads_.size());
        {
            std::lock_guard lock(lock_);
            job_ = &job;
            count_ = count;
            next_ = 0;
            tickets_ = wake;
            busy_ = wake;
        }
        for (size_t i = 0; i < wake; i++) wake_.notify_one();
    }
    void Wait() {
        if (job_) Take();
        std::unique_lock lock(lock_);
        busy_ -= tickets_;
        tickets_ = 0;
        done_.wait(lock, [&] { return busy_ == 0; });
        job_ = nullptr;
    }

private:
    void Take() {
        for (size_t i = next_++; i < count_; i = next_++) (*job_)(i);
    }

    void Work() {
        for (;;) {
            {
                std::unique_lock lock(lock_);
                wake_.wait(lock, [&] { return stop_ || tickets_ > 0; });
                if (stop_) return;
                tickets_--;
            }
            Take();
            std::lock_guard lock(lock_);
            if (--busy_ == 0) done_.notify_one();
        }
    }

    std::vector<std::thread> threads_;
    std::mutex lock_;
    std::condition_variable wake_;
    std::condition_variable done_;
    const std::function<void(size_t)>* job_ = nullptr;
    size_t count_ = 0;
    std::atomic<size_t> next_ = 0;
    size_t tickets_ = 0;  // wakes Start gave that no worker took yet
    size_t busy_ = 0;
    bool stop_ = false;
};

// a texture view as the draw needs it; Texture pointers live as long as the backend
struct ViewKey {
    const Texture* tex = nullptr;
    uint32_t dimension = 0;
    uint32_t mapping = 0;
    uint32_t fits = 0;
    uint32_t unused = 0;  // keeps the hashed bytes defined
    bool operator==(const ViewKey&) const = default;
};

struct ViewKeyHash {
    size_t operator()(const ViewKey& k) const { return size_t(Hash64(&k, sizeof(k))); }
};

struct FetchHash {
    size_t operator()(const std::array<uint32_t, 6>& f) const { return size_t(Hash64(f.data(), sizeof(f))); }
};

class D3D12Backend final : public Backend, public Context {
    gpu::MappedCaptures city_pool_;
    CaptureSource* MappedCaptures() override {
        return city_pool_.Count() ? &city_pool_ : nullptr;
    }
    void InitCityPool();
public:
    ~D3D12Backend() override;
    bool PreparePipelines(std::span<const PipelineInput> inputs);
    uint64_t MakeUiTexture(uint32_t width, uint32_t height, const uint8_t* rgba) override;
    void QueueUiTextureDelete(uint64_t texture) override { ui_delete_.push_back(texture); }
    bool Init(uint32_t width, uint32_t height) override;
    void Adopt(Shader& s, const std::string& hlsl) override;
    void Draw(const State& s, const DrawArgs& a) override;
    bool BatchesDraws() const override { return !ext_ && !cap_ && !open_queries_ && !extended_queries_.Open(); }
    bool BatchesAhead() const override {
        return decode_ahead_ && BatchesDraws() && !layered_recording_ && !wide_tiles_;
    }
    void DrawBatchAhead(size_t count, const DrawSource& get, const std::function<void()>& prepare_next) override;
    bool BatchesAdjacentTiles() const override {
        return wide_tiles_ && BatchesDraws() && !layered_recording_ && !batch_balance_;
    }
    void DrawAdjacentTileGroups(size_t first, size_t count, const DrawSource& get) override;
    void DrawBatch(size_t count, const DrawSource& get, const DrawFinish& finish) override;
    void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
               const Rect* rect) override;
    void Resolve(const State& s, const ResolveArgs& r) override;
    void ResolvePair(const State& s, const ResolveArgs& depth, const ResolveArgs& color) override;
    const WorldLayout* WorldPath() const override {
        return combined_renderer_ && !ext_ && !layered_recording_ && !open_queries_ && !extended_queries_.Open() &&
               !use_lane_vertex_ && !compare_lane_vertex_ && !use_contained_uploads_ && !compare_contained_uploads_
            ? app::kGame.world_layout : nullptr;
    }
    void WorldScratch(WorldPhase phase, uint32_t base, uint32_t origin_y) override {
        // Identical guest fetch words can now refer to a different host texture on every lane.
        if (phase != world_phase_ || base != world_scratch_) Unbind();
        world_phase_ = phase;
        world_single_submission_ = phase == WorldPhase::Combined;
        world_scratch_ = base;
        world_origin_y_ = origin_y;
    }
    bool CanLayerDepthNormal() const override;
    bool CanLayerDepthNormalDraw(const State& s, std::span<const Rect, 2> tiles) const override {
        return app::kGame.shared_depth_normal && app::kGame.shared_depth_normal(s, tiles);
    }
    bool BeginLayeredDepthNormal(const State& clear, std::span<const Rect, 2> tiles, const float color[4],
                                 float z, uint32_t stencil, size_t count, const SharedTileDraws& visit,
                                 const SharedTileBatches& batches) override;
    bool RestoreLayeredDepthNormal(const State& clear) override;
    void EndLayeredDepthNormal() override;
    void Copy(const CopyArgs& c) override;
    void Present(const uint32_t front[6]) override;
    void SetGammaRamp(const GammaRamp& ramp) override { gamma_.Set(ramp); }
    void BeginQuery(uint32_t query) override;
    void EndQuery(uint32_t query) override;
    bool QueryResult(uint32_t query, uint32_t& samples) override;
    void BeginQueryExtended(uint32_t query) override;
    void EndQueryExtended(uint32_t query) override;
    QueryStatus QueryResultExtended(uint32_t query, QueryCounts& counts) override;
    bool Lost() override { return lost_.load(std::memory_order_relaxed); }

    // Context
    ID3D12Device* Device() override { return dev_.Get(); }
    ID3D12GraphicsCommandList* List() override { return L().cl.Get(); }
    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) override;
    void Release(ComPtr<ID3D12Resource> r) override { CurrentFrame().garbage.push_back(std::move(r)); }
    D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) override { return Rtv(t.view); }
    void Unbind() override;
    ID3D12Resource* Feedback(Target& t) override;
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps,
              float mul, DXGI_FORMAT rtv) override;
    void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
              uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
              float blend) override;
    void Capture(Target& t, const char* tag, float mul) override;
    float Scale() const override { return scale_; }
    void GuestSize(uint32_t& w, uint32_t& h) const override {
        w = guest_w_;
        h = guest_h_;
    }
    uint64_t Presents() const override { return presents_; }

private:
    bool CreateDevice();
    bool CreateSwapChain();
    bool CreateHeaps();
    bool CreateRootSignature();
    void CreateFrames();
    void CreateGpuTiming();
    void BeginGpuTiming();
    void EndGpuTiming();
    void RetireGpuTiming();
    void FailGpuTiming(const char* reason);
    void LoadPipelineCache();
    void CachePipeline(const BuiltPipeline& b);
    void WritePipeline(const BuiltPipeline& b);
    void StorePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                       ID3D12PipelineState* pso);

    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    void Begin();
    void Submit(bool wait);
    void WaitFence(uint64_t value);
    uint64_t RingRoom(uint64_t size, uint64_t align);
    Alloc Upload(uint64_t size, uint64_t align);
    Alloc UploadTexels(uint64_t size);
    D3D12_GPU_VIRTUAL_ADDRESS UploadConstants(const void* data, uint32_t size);
    D3D12_GPU_VIRTUAL_ADDRESS HeldConstants(uint32_t root, const void* data, uint32_t size);
    uint32_t AllocViews(uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE ViewCpu(uint32_t i) const;
    D3D12_GPU_DESCRIPTOR_HANDLE ViewGuest(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE Rtv(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE CopyView(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE TextureView(uint32_t i) const;
    D3D12_CPU_DESCRIPTOR_HANDLE Dsv(uint32_t i) const;

    // targets
    uint32_t TargetHeight(const State& s) const;
    Target* EnsureTarget(const Surface& sf, bool depth, uint32_t width, uint32_t height, float scale_override = 0);
    float ShadowScale(const State& s) const {
        if (!shadow_side_ || ext_ || !app::kGame.shadow_map_side) return 0;
        const uint32_t native = app::kGame.shadow_map_side(s);
        if (!native) return 0;
        const float scale = float(shadow_side_) / native;
        return scale != scale_ ? scale : 0;
    }
    void DropTargets();
    bool NativeColor(const State& s) const {
        return scale_ != 1.0f && !ext_ && app::kGame.native_color_target && app::kGame.native_color_target(s);
    }
    Target* ColorTarget(const State& s, uint32_t i, uint32_t height);
    Target* DepthTarget(const State& s, uint32_t height);
    uint32_t SpanTiles(const Target& t) const;
    void ClearTarget(Target& t, uint32_t flags, const float color[4], float z, uint8_t stencil, const D3D12_RECT* rects,
                     uint32_t count);
    void ClearSpan(const Target& cleared, uint32_t flags, const float color[4], float z, uint8_t stencil);
    void ApplySpanClear(Target& t);

    // shaders and pipelines
    Variant* EnsureVariant(Shader* s, const ShaderOptions& opt);
    Variant* UiVariant(const Variant& source);
    Variant* FindVariant(Shader* s, const ShaderOptions& opt, bool warm = false);
    void WarmShaderArchiveEntry(bool vertex, const uint32_t* code, size_t words);
    void BuildArchiveVariants(bool parallel);
    ID3D12PipelineState* EnsurePipeline(const PipelineKey& k, const Variant& vs, const Variant* ps);
    ID3D12PipelineState* FindPipeline(const PipelineKey& k, const Variant& vs, const Variant* ps);
    ComPtr<ID3D12PipelineState> MakePipeline(const BuiltPipeline& b, bool async) const;
    void TakeBuilt();
    bool Async() const { return app::Get().async_shaders && !cap_ && !extended_queries_.Measuring(); }
    void FillPipelineDesc(const PipelineKey& k, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const;
    void WarmResolvePipelines();
    ID3D12PipelineState* EnsureResolvePipeline(DXGI_FORMAT rtv, bool ms, bool filter = false, bool display_gamma = false,
                                              bool dual = false);
    GammaConstants gamma_;
    uint32_t Samples(uint32_t want);
    uint32_t HostSamples(uint32_t title) const { return title > 1 ? msaa_ : title; }

    // textures
    static constexpr uint32_t kVirtualTexturePages = 512;
    uint32_t virtual_texture_pages_ = kVirtualTexturePages;
    Resolved* FindResolved(const xenos::TextureFetch& t, const TextureBinding& b, ShaderStage stage, uint32_t slot);
    Resolved* FindStackedResolved(const xenos::TextureFetch& t, ShaderStage stage, uint32_t slot);
    void TexFlags(const State& s, const ShaderInfo& info, ShaderStage stage, uint8_t flags[32]);
    Shown FillTextureView(const TextureBinding& b, const uint32_t fetch[6], const xenos::TextureFetch& t,
                          uint32_t at, ShaderStage stage, uint32_t slot, bool& authored_mips,
                          D3D12_CPU_DESCRIPTOR_HANDLE* source);
    uint32_t MakeTextureView(const ViewKey& key, const D3D12_SHADER_RESOURCE_VIEW_DESC& v);
    Texture* EnsureTexture(const xenos::TextureFetch& t);
    ComPtr<ID3D12Resource> PlaceTexture(const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state);
    Texture* FrameTexture(const uint32_t fetch[6], const xenos::TextureFetch& t);
    void HashAhead();
    uint64_t NextHash(Texture& tex);
    void CheckBytes(Texture& tex, const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels);
    void UploadTexture(Texture& tex, const xenos::TextureFetch& t);
    void UploadRows(ID3D12Resource* res, uint32_t sub, const std::vector<uint8_t>& rows, uint32_t pitch);
    void LatchPackKey(Texture& tex, const xenos::TextureFetch& t);
    void LatchPackImage(Texture& tex);
    void CreatePackTexture(Texture& r, const texturedumper::Image& img);
    void ReleasePackTextures();
    D3D12_SAMPLER_DESC SamplerDesc(const TextureBinding& b, const uint32_t fetch[6], const xenos::TextureFetch& t,
                                  int sharpness) const;
    void NextSamplerHeap();
    uint32_t SamplerRun(const D3D12_SAMPLER_DESC* descs, uint32_t n);
    D3D12_GPU_DESCRIPTOR_HANDLE SamplerTable(uint32_t first) const;
    D3D12_GPU_DESCRIPTOR_HANDLE LinearSamplers();
    uint32_t BindTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t first, uint32_t slots,
                          uint32_t* samplers, bool& made, const TextureWords* words = nullptr);
    uint32_t BindVertexTable(ID3D12Resource* resource, uint64_t bytes);
    void NullViews(uint32_t first, uint32_t count);
    void BindViews(const State& s, const ShaderInfo& vs, const ShaderInfo& ps, const DrawUpload* reuse = nullptr,
                   const TextureWords* words = nullptr, bool defer_vertices = false);
    void BindRawVertices();
    const DrawUpload* FindDrawUpload(const DrawUploadKey& key) const;
    void BindDrawUpload(const DrawUpload& upload, D3D12_PRIMITIVE_TOPOLOGY& topology, uint32_t& count,
                         uint32_t& min, uint32_t& max);
    void RememberDrawUpload(const DrawUploadKey& key, D3D12_PRIMITIVE_TOPOLOGY topology, uint32_t count,
                            uint32_t min, uint32_t max, D3D12_GPU_VIRTUAL_ADDRESS fetch, const State* tile = nullptr);
    void PublishDrawUploads(size_t lanes);
    void InvalidateDrawUploads();
    bool DrawViewsFit(size_t count, size_t lanes) const;

    // draws
    struct Bound {
        uint32_t w = 0;  // title pixels
        uint32_t h = 0;
        float scale = 1;
        Target* rt = nullptr;  // the first colour target
        Target* ds = nullptr;
        Target* rt0 = nullptr;  // capture diagnostics must not mistake the first used MRT for RT0
    };
    bool BindTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b);
    bool BindDrawTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b);
    void FillDrawConstants(const State& s, const Bound& b, DrawConstants& c) const;
    void DrawShaderOptions(const State& s, ShaderOptions& vs, ShaderOptions& ps, TextureWords* words = nullptr);
    ComPtr<ID3D12Device2> layered_device_;
    struct LayeredSurface {
        ComPtr<ID3D12Resource> array;
        ComPtr<ID3D12DescriptorHeap> heap;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    };
    LayeredSurface layered_color_, layered_depth_;
    Target* layered_rt_ = nullptr;
    Target* layered_ds_ = nullptr;
    Rect layered_tiles_[2]{};
    uint32_t layered_w_ = 0, layered_h_ = 0;
    size_t layered_pending_ = 0;
    uint64_t layered_submissions_saved_ = 0;
    bool layered_recording_ = false;
    WorldPhase world_phase_ = WorldPhase::Original;
    uint32_t world_scratch_ = 0, world_origin_y_ = 0;
    bool WorldLighting() const { return world_phase_ == WorldPhase::Upper || world_phase_ == WorldPhase::Lower; }
    // The lower tile leaves its result at the guest's original key for subsequent passes.
    static constexpr uint32_t kWorldUpperKey = 0xFFFFFFFEu, kWorldFullKey = 0xFFFFFFFFu;
    uint64_t WorldResolveKey(uint32_t base, uint64_t key) const {
        if (base == world_scratch_ && base) {
            if (world_phase_ == WorldPhase::Upper) key = kWorldUpperKey;
            if (world_phase_ == WorldPhase::Full) key = kWorldFullKey;
        }
        return ResolvedKey(base, key);
    }
    struct LayeredWork {
        uint64_t worker_draws = 0, serial_draws = 0;
        uint64_t worker_batches = 0, serial_batches = 0;
        uint64_t attempts = 0, top_installed = 0, bottom_installed = 0;
        uint64_t upper_candidates = 0, upper_installed_draws = 0, lower_fallback_draws = 0;
    } layered_work_;
    void ReportLayeredWork();
    bool RecordLayeredBatch(size_t count, const DrawSource& draws);
    struct LayeredShader {
        std::atomic<bool> ready{false};
        std::vector<uint8_t> dxil;
    };
    std::unordered_map<const Variant*, std::shared_ptr<LayeredShader>> layered_shaders_;
    struct LayeredPso {
        PipelineKey key;
        ComPtr<ID3D12PipelineState> pipeline;
    };
    std::unordered_multimap<uint64_t, LayeredPso> layered_psos_;
    ID3D12PipelineState* LayeredPipeline(const PipelineKey& key, const Variant& vs, const Variant& ps);
    const std::vector<uint8_t>* LayeredVertexCode(const Variant& vs);
    bool PrepareLayeredSurface(Target& target, LayeredSurface& surface);
    bool InstallLayeredTile(const State& clear, uint32_t tile);
    bool LayeredDrawEligible(const State& s, const DrawArgs& a, const State& clear, PipelineKey& key,
                             Variant*& vs, Variant*& ps);
    void BindLayeredTargets(PipelineKey& k, Bound& bound);
    bool LayeredConstantsAndViewports(const State& s, DrawConstants& c);
    Rect GuestScissor(const State& s, uint32_t w, uint32_t h) const;
    D3D12_RECT HostRect(const Rect& r, float scale) const;
    bool UploadIndices(const DrawArgs& a, D3D12_PRIMITIVE_TOPOLOGY& topo, uint32_t& count, uint32_t& min,
                       uint32_t& max, bool native16, bool mapped);
    bool UploadDirectIndices(const DrawArgs& a, uint32_t& min, uint32_t& max, bool native16, bool mapped);
    D3D12_GPU_VIRTUAL_ADDRESS UploadStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max,
                                           bool native_restart);
    void BindConstants(const State& s, D3D12_GPU_VIRTUAL_ADDRESS fetch, DrawConstants& c, const Target* rt,
                       uint32_t src_blend, const DrawUpload* tile = nullptr);
    void BindFloats(uint32_t root, const uint8_t* be, const uint64_t (&read)[2], TileFloats replay = {});
    void FillKeyStates(const State& s, float scale, PipelineKey& k) const;

    // present
    void ResizeSwap();
    void BlitToSwap(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, UINT mapping, uint32_t w,
                    uint32_t h);
    void RetireUiTextures();
    void RecycleUiSlots(Frame& frame);
    void RenderUi();
    void ShowFrame(const xenos::TextureFetch& t);
    bool CopyResolve(Target& src, Resolved& dst, const ResolveArgs& r, Target* depth = nullptr, Resolved* z = nullptr);
    void LatchCpuRead(const uint32_t fetch[6]);
    void ReadBackResolve(CpuRead& read, Resolved& from);
    void LandCpuReads();
    Resolved& EnsureResolved(uint64_t key, DXGI_FORMAT format, uint32_t w, uint32_t h, uint32_t faces, float scale);
    void DropSpare(std::unordered_multimap<uint64_t, Resolved>::iterator it);
    void DropResolved(uint32_t base);
    void CopyResolved(Resolved& from, Resolved& to, const Rect& src, const Rect& dst);

    // passes
    ID3D12PipelineState* EnsurePassPipeline(const std::string& hlsl, const char* entry, DXGI_FORMAT rtv, float blend);
    void ShaderView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t slot);
    void FullScreen(ID3D12PipelineState* pso, uint32_t views, const float p[8]);

    // F3 capture under XEX_CAPTURE_DIR, else captures beside the exe: the next frame's draws listed, each target
    // saved as the frame leaves it
    void StartCapture();
    void FinishCapture(const xenos::TextureFetch& front);
    void SavePresentedFrame(const xenos::TextureFetch& front);
    bool CapStep(Target* rt);
    void CapSave(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, DXGI_FORMAT view, uint32_t samples, bool depth,
                 uint32_t w, uint32_t h, float mul, const std::string& name,
                 UINT mapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING, bool display_gamma = false);
    void CapSave(Target& t, const std::string& name, float mul);
    void CapRaw(Resolved& r, const std::string& name);
    void CapState(const State& s);
    void CapFetch(const uint32_t fetch[6], const xenos::TextureFetch& t);
    void CapShader(const Shader* sh, const ShaderOptions& opt, uint64_t key);
    void CapConstants(const char* stage, const uint8_t* be, const ShaderInfo& info);
    void CapStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max);
    void StartPixelCapture();
    void CapPixel(const Bound& bound, uint32_t step);
    void FinishPixelCapture();
    void StartSampleCapture();
    void FinishSampleCapture();
    FILE* cap_ = nullptr;
    bool capture_shared_present_ = false;
    bool layered_compare_ = false, layered_frame_enabled_ = true;
    uint32_t shared_active_frames_ = 0;
    uint64_t shared_window_draws_ = 0;
    std::unordered_set<uint64_t> cap_shaders_;  // variant keys whose HLSL this capture wrote
    std::filesystem::path cap_dir_;
    uint32_t cap_i_ = 0;
    Target* cap_rt_ = nullptr;
    uint64_t cap_shader_key_ = 0;
    uint32_t cap_resolve_base_ = 0;
    uint32_t cap_shader_draws_ = 0, cap_resolve_images_ = 0;
    static constexpr uint32_t kCapturePixels = 32768;
    static constexpr uint32_t kCapturePixelStride = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    struct CapturedPixel { uint32_t step, x, y; };
    bool cap_pixel_enabled_ = false;
    uint32_t cap_pixel_x_ = 0, cap_pixel_y_ = 0;
    HRESULT cap_pixel_error_ = S_OK;
    ComPtr<ID3D12Resource> cap_pixel_read_;
    std::vector<CapturedPixel> cap_pixels_;
    uint32_t cap_pixel_skips_[6] = {};  // no RT0, format, MSAA, bounds, capacity, readback failure
    // Independent of title queries. Only the serial F3 path can record samples.
    static constexpr uint32_t kCaptureSamples = 32768;
    ComPtr<ID3D12QueryHeap> cap_sample_heap_;
    ComPtr<ID3D12Resource> cap_sample_read_;
    std::vector<uint32_t> cap_sample_steps_;
    bool cap_samples_ = false;

    ComPtr<IDXGIFactory4> factory_;
    ComPtr<ID3D12Device> dev_;
    std::unique_ptr<ReadyUploadChunks<UploadChunk>> ready_uploads_;
    std::unique_ptr<ReadyUploadChunks<UploadChunk>> ready_serial_uploads_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12Resource> bb_[kFrames];
    ComPtr<ID3D12DescriptorHeap> view_heap_, sampler_heap_, rtv_heap_, dsv_heap_, ui_heap_;
    struct UiTexture { ComPtr<ID3D12Resource> resource; uint32_t slot; uint64_t bytes; };
    std::unordered_map<uint64_t, UiTexture> ui_textures_;
    std::vector<uint32_t> ui_free_slots_;
    std::vector<uint64_t> ui_delete_;
    uint32_t ui_next_slot_ = 1;
    uint64_t ui_texture_bytes_ = 0;
    uint32_t view_inc_ = 0, sampler_inc_ = 0, rtv_inc_ = 0, dsv_inc_ = 0;
    // These heaps stay fixed for the device lifetime. Sampler heaps rotate separately.
    D3D12_CPU_DESCRIPTOR_HANDLE view_cpu_{}, copy_cpu_{}, texture_cpu_{}, rtv_cpu_{}, dsv_cpu_{};
    D3D12_GPU_DESCRIPTOR_HANDLE view_gpu_{};
    ComPtr<ID3D12DescriptorHeap> copy_heap_;  // copied into tables: kPsTextures null views, then each frame's raw ring
    ComPtr<ID3D12DescriptorHeap> texture_view_heap_;
    std::unordered_map<ViewKey, uint32_t, ViewKeyHash> texture_views_;  // to their slot in texture_view_heap_
    uint32_t texture_view_resets_ = 0;  // times texture_views_ started over
    std::vector<uint32_t> free_rtv_, free_dsv_;
    ComPtr<ID3D12RootSignature> root_;
    ComPtr<ID3D12Fence> fence_;
    std::shared_ptr<latency::FrameFence> latency_fence_;
    HANDLE event_ = nullptr;
    bool started_ = false;  // Init went through
    bool present_failed_ = false;  // logged once
    std::atomic<bool> lost_{false};
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    uint64_t presents_ = 0;
    bool tearing_ = false;
    uint32_t swap_w_ = 0, swap_h_ = 0;
    uint32_t guest_w_ = 0, guest_h_ = 0;
    Presentation presentation_;
    float scale_ = 1;
    uint32_t shadow_side_ = 0;
    uint32_t msaa_ = 1;      // host samples of the title's multisampled targets
    uint32_t msaa_set_ = 0;  // app::Settings::msaa they came from
    Extension* ext_ = nullptr;

    std::unordered_map<uint64_t, Target> targets_;
    // a clear of a target's EDRAM range, held until the target is next drawn to, read or cleared
    struct SpanClear {
        uint32_t flags = 0;
        float color[4] = {};
        float z = 0;
        uint8_t stencil = 0;
    };
    std::unordered_map<const Target*, SpanClear> span_clears_;
    // before textures_, so their placed resources go first
    std::vector<ComPtr<ID3D12Heap>> texture_heaps_;
    uint64_t texture_heap_used_ = 0;
    std::unordered_map<uint64_t, Texture> textures_;
    std::unordered_map<uint64_t, Texture> pack_textures_;  // by pack key, shared by the textures drawing them
    bool hd_ui_ = false;
    std::unordered_map<uint64_t, Texture> ui_art_;
    std::unordered_map<uint64_t, std::shared_ptr<Variant>> ui_variants_;
    std::unordered_map<std::array<uint32_t, 6>, Texture*, FetchHash> frame_textures_;  // by fetch constant, this frame
    std::vector<Texture*> hash_ahead_;
    std::function<void(size_t)> hash_job_ = [this](size_t i) { TakeHash(*hash_ahead_[i]); };
    WorkPool pool_;  // after what its jobs use, so it stops first
    std::unordered_map<uint64_t, Resolved> resolved_;  // by ResolvedKey
    std::unordered_map<uint64_t, StackedResolved> stacked_resolved_;
    uint64_t resolve_revision_ = 0;
    std::unordered_multimap<uint64_t, Resolved> spare_resolved_;  // earlier formats or sizes of a key
    std::unordered_map<uint32_t, CpuRead> cpu_reads_;  // by address
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pass_pipelines_;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pipelines_;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> resolve_pipelines_;
    std::unordered_map<uint64_t, uint32_t> sampler_sets_;
    uint32_t samplers_used_ = 0;
    // sampler_heap_ is sampler_heaps_[sampler_at_]; each one's fence is past its last draws
    ComPtr<ID3D12DescriptorHeap> sampler_heaps_[kSamplerHeaps];
    uint64_t sampler_fences_[kSamplerHeaps] = {};
    uint32_t sampler_at_ = 0;
    uint32_t sampler_switches_ = 0;
    int texture_sharpness_ = TextureSharpness(); // held across preparation and every joined worker
    // a stage slot's last texture readied in a batch, so the draws after it with the same fetch skip the lookups
    struct PreparedSlot {
        const TextureBinding* binding = nullptr;
        int sharpness = 0;
        uint32_t fetch[6] = {};
        uint32_t heap = 0;  // sampler_switches_ once its sampler was made
        ID3D12Resource* res = nullptr;
        D3D12_RESOURCE_STATES* state = nullptr;
    };
    PreparedSlot prepared_[2][kPsTextures];
    // the target registers the last prepared draw readied its targets for, all of them false at a batch's start
    std::array<uint32_t, 12> prepared_targets_{};
    bool targets_prepared_ = false;
    bool world_single_submission_ = false;  // fixed until all workers have joined
    // every texture slot a batch prepared, so a draw sharing an earlier draw's texture skips finding it again
    struct PreparedKey {
        uint32_t fetch[6] = {};
        const TextureBinding* binding = nullptr;
        uint32_t slot = 0;  // vertex slots first, then pixel
        int sharpness = 0;
        bool operator==(const PreparedKey&) const = default;
    };
    // open addressed and emptied by a new generation per batch, so finding a slot allocates nothing
    struct PreparedEntry {
        PreparedKey key;
        PreparedSlot slot;
        uint32_t generation = 0;
    };
    static constexpr size_t kPreparedEntries = 1 << 14;  // a power of two, far past a batch's textures
    std::vector<PreparedEntry> prepared_batch_ = std::vector<PreparedEntry>(kPreparedEntries);
    uint32_t prepared_generation_ = 1;
    PreparedEntry* FindPrepared(const PreparedKey& k, bool& added, bool insert = true);
    void ClearPrepared();
    std::ofstream pipeline_cache_;  // each pipeline appended as it is made
    std::mutex pipeline_write_lock_;
    std::unique_ptr<PipelineCacheWriter<BuiltPipeline>> pipeline_writer_;
    VariantWarmup variant_warmup_;
    struct PackedVariant { uint64_t key; std::vector<uint8_t> dxil; };
    std::unordered_map<uint64_t, PackedVariant> packed_variants_; // populated during archive warmup only
    std::unordered_multimap<uint64_t, std::shared_ptr<Shader>> archive_shaders_;
    size_t warmed_variants_ = 0; // written only during renderer startup
    std::atomic<size_t> used_warm_variants_{0};
    // async shaders: pipelines on the build threads and those they made
    std::unordered_set<uint64_t> building_;
    std::vector<BuiltPipeline> built_;
    std::mutex built_lock_;
    std::atomic<bool> built_ready_{false};

    // what the last draw set on the command list, set again only where a draw differs; Unbind forgets it
    struct Binds {
        bool valid = false;
        TargetViews targets;
        struct {
            std::array<uint32_t, 13> key{};
            Bound bound;
            uint32_t rt_formats[4]{};
            uint32_t ds_format = 0, samples = 1;
        } worker_targets;
        D3D12_VIEWPORT viewport{};
        D3D12_RECT scissor{};
        float blend[4] = {};
        uint32_t stencil_ref = 0;
        ID3D12PipelineState* pso = nullptr;
        D3D12_PRIMITIVE_TOPOLOGY topology{};
        UINT64 roots[kRootCount] = {};  // constant buffers, view and sampler tables
        // the textures a stage's last draw bound, vertex then pixel
        struct Stage {
            const ShaderInfo* info = nullptr;  // null: none kept
            MaterialSampling material{};
            uint32_t aniso = 0;
            uint32_t fetch[kPsTextures][6] = {};
            uint32_t table = 0;
            uint32_t samplers[kPsTextures] = {};
        } stages[2];
    };
    // a stage's texture tables made since Unbind, independent of the raw vertex resource
    struct Table {
        const ShaderInfo* info;
        MaterialSampling material{};
        uint32_t aniso;
        uint32_t fetch[kPsTextures][6];
        uint32_t table;
        uint32_t samplers[kPsTextures];
        Shown shown[kPsTextures];
    };
    // true where now differs from what the last draw set, which keeps it
    template <class T>
    bool Latch(T& last, const T& now) {
        bool same = L().binds.valid && std::memcmp(&last, &now, sizeof(T)) == 0;
        std::memcpy(&last, &now, sizeof(T));
        return !same;
    }

    // a thread recording draws: its command list, upload ring and descriptors per frame, and what its last draws set.
    // lanes_[0] is the render thread's; the others record a batch's draws side by side (DrawBatch)
    struct Lane {
        UploadSample uploads[3];
        size_t layered_completed = 0;  // this lane's submitted sidecar draws, consumed after the batch joins
        ParentUploadProbe::Lane* parent_probe = nullptr;
        SparseUploadLane* sparse_probe = nullptr;
        BatchVertexCopies::Lane batch_copy;
        SparseWriteLane* sparse_writes = nullptr;
        SparseUploadObservers* sparse_observers = nullptr;
        SparseLifetimeLane* lifetime_events = nullptr;
        size_t lifetime_lane = 0;
        SnapshotStats snapshots;
        LanePerf perf;
        ComPtr<ID3D12GraphicsCommandList> cl;
        ComPtr<ID3D12CommandAllocator> allocs[kFrames];  // lanes_[0] records with Frame::alloc
        UploadChunks rings[kFrames];
        gpu::MappedCaptures::Pins city_pins[kFrames];
        uint64_t mapped_draws = 0, mapped_bytes = 0, outside_draws = 0;
        gpu::MappedCaptures::ShadowStats shadow;
        bool count_shadow = false;
        uint32_t views[kFrames] = {};  // used of its slice of each frame's descriptors
        uint32_t view_base = 0;
        uint32_t view_count = kRenderLaneViews;
        uint64_t chunk_size = kUploadSize;
        uint64_t unbinds = 0;  // unbinds_ as of its last batch
        Binds binds;
        std::unordered_map<uint64_t, Table> tables[2];  // vertex then pixel
        std::array<RawVertexTable, kRawVertexTables> raw_tables{};  // immutable descriptors until RecycleLanes
        // the last constant blocks bound, skipped when unchanged; no address means upload again
        uint8_t const_last[kRootCount][kConstBytes] = {};
        D3D12_GPU_VIRTUAL_ADDRESS const_gpu[kRootCount] = {};
        uint32_t const_size[kRootCount] = {};  // HeldConstants: bytes of the upload
        uint64_t const_held[kRootCount][2] = {};  // the float constant blocks const_gpu holds, as ShaderInfo::constants
        TileFloats replayed[2]{};
        PipelineKey last_key;  // the last draw's, found again without a hash
        ID3D12PipelineState* last_pso = nullptr;
        // pipelines and sampler sets found before, so draws skip shared_lock_; the sets until the heap switches
        std::unordered_map<uint64_t, ID3D12PipelineState*> pipelines;
        std::unordered_map<uint64_t, uint32_t> sampler_sets;
        uint32_t sampler_switches = 0;
        // variants by options and shader hash and texture views by slot, found before; the views until texture_views_ starts over
        std::unordered_map<uint64_t, Variant*> kept_variants;
        std::unordered_map<ViewKey, uint32_t, ViewKeyHash> texture_views;
        uint32_t view_resets = 0;
        // each stage's last variant, found again without a hash, vertex then pixel
        struct LastVariant {
            Shader* shader = nullptr;
            ShaderOptions opt;
            Variant* variant = nullptr;
        } variants[2];
        uint32_t draw_samplers[2][kPsTextures] = {};  // BindViews' sampler slots, vertex then pixel
        TextureWords draw_texture_words[2];  // current draw only, before and after variant selection
        // per draw scratch, kept to save allocations
        std::vector<uint32_t> index_src;
        std::vector<uint32_t> index_out;
        std::vector<VertexFetchConstant> stream_consts;
        std::vector<std::pair<std::pair<const uint8_t*, uint32_t>, uint32_t>> stream_copies;
        std::vector<KeptVertices> kept_vertices = std::vector<KeptVertices>(kKeptUploads);
        std::unique_ptr<ContainedUploads> contained_uploads;
        std::unique_ptr<LaneVertexUploads> lane_uploads;
        std::vector<KeptIndices> kept_indices = std::vector<KeptIndices>(kKeptUploads);
        std::vector<SnapshotVertices> snapshot_vertices = std::vector<SnapshotVertices>(kKeptUploads);
        std::vector<SnapshotIndices> snapshot_indices = std::vector<SnapshotIndices>(kKeptUploads);
        uint64_t upload_epoch = 1;
        uint64_t snapshot_storage_epoch = 1;  // immutable uploads ignore guest-memory fence changes
        ID3D12Resource* vertex_chunk = nullptr;  // the ring chunk the bound vertex view covers
        uint64_t vertex_size = 0;
        D3D12_INDEX_BUFFER_VIEW index_view{};
        bool stream_upload_valid = false;
        uint64_t stream_upload_bytes = 0;
        std::vector<DrawUpload> pending_uploads = std::vector<DrawUpload>(kPendingDrawUploads);
        size_t pending_upload_count = 0;
        uint64_t draw_fences = 0;  // DrawArgs::fences of the last draw
    };
    static thread_local Lane* t_lane_;  // a batch lane's, null on the render thread
    static std::vector<std::unique_ptr<Lane>> MakeLanes();
    std::vector<std::unique_ptr<Lane>> lanes_ = MakeLanes();
    // Fixed storage: workers only read this table and write their own pending slots. The render thread publishes
    // after the join, so a later tile/batch can use another lane's already-complete immutable uploads without locks.
    std::vector<DrawUpload> draw_uploads_ = std::vector<DrawUpload>(kDrawUploadEntries);
    std::array<uint8_t, kDrawUploadSets> draw_upload_next_{};
    uint64_t draw_upload_generation_ = 1;
    uint64_t unbinds_ = 0;  // the render thread's Unbinds, which lanes follow at their next batch
    std::vector<std::pair<const State*, const DrawArgs*>> batch_;
    std::unique_ptr<ParentUploadProbe> parent_upload_probe_;
    std::unique_ptr<BatchVertexCopies> batch_copies_;
    bool distribute_copies_ = false, measure_copies_ = false;
    bool compare_upload_cuts_ = false, upload_cuts_ = false;
    bool compare_quads_ = false, fast_quads_ = false;
    bool compare_ahead_ = false, decode_ahead_ = false;
    static constexpr size_t kSubmissionLimit = 131072;
    std::unique_ptr<BatchVertexCopies::Submission[]> submissions_;
    size_t submission_count_ = 0;
    BatchVertexCopies::Totals copy_totals_;
    std::array<BatchVertexCopies::Totals, 8> copy_early_{};
    unsigned copy_submission_ = 0;
    HANDLE copy_request_ = nullptr;
    HANDLE ahead_enabled_ = nullptr;
    HANDLE small_city_bypass_ = nullptr;
    bool small_city_ = false;
    bool city36_ = false, compare36_ = false;
    unsigned city_frames_ = 0;
    HANDLE shadow_bypass_ = nullptr;
    bool shadow_views_ = false;
    unsigned shadow_frames_ = 0;
    std::chrono::steady_clock::time_point copy_start_;
    unsigned copy_window_ = 0, copy_frames_ = 0;
    void AdvanceBatchCopies();
    std::unique_ptr<std::array<SparseUploadLane, kLanes>> sparse_upload_probe_;
    std::unique_ptr<std::array<SparseWriteLane, kLanes>> sparse_writes_;
    std::unique_ptr<SparseWriteSurvey> sparse_survey_;
    bool compare_sparse_writes_ = false;
    HANDLE sparse_write_stop_ = nullptr;
    HANDLE sparse_survey_request_ = nullptr;
    void AdvanceSparseWrites(bool survey_request, bool stop_request);
    HANDLE lifetime_request_ = nullptr;
    std::unique_ptr<LifetimeRecording> lifetime_;
    void JoinLifetime();
    void AdvanceLifetime(bool begin);
    void LifetimeVertexRead(const DrawArgs&, const ShaderInfo&, uint32_t, uint32_t, bool, bool, const DrawUpload*);
    double parent_probe_ms_ = 0;
    bool batch_balance_ = false;  // opt-in until measured with the same scene and CPU environment
    bool wide_tiles_ = false, compare_wide_tiles_ = false;
    unsigned wide_tile_reports_ = 0;
    uint64_t wide_tile_epoch_ = 0;
    std::vector<std::pair<const State*, const DrawArgs*>> tiled_entries_;
    size_t RecordDrawGroup(size_t first, size_t count, const DrawSource& get, const DrawFinish& finish,
                           const std::function<void()>& prepare_next = {});
    bool TargetsReadyForAppend(const State& s) const;
    bool PreparedForAppend(const State& last, const State& next);
    bool native_strip16_ = false;
    std::shared_mutex shared_lock_;  // variants, pipelines, samplers and texture views, which lanes find or make
    WorkPool lane_pool_;  // after what its jobs use, so it stops first
    Lane& L() const { return t_lane_ ? *t_lane_ : *lanes_[0]; }
    bool OnRenderThread() const { return !t_lane_; }
    UploadChunks& LaneRing() const { return L().rings[frame_ % kFrames]; }
    void Rebind();
    void RecycleLanes();
    void Prepare(const State& s);
    void PrepareTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t slots);
    void RecordLane(Lane& lane, size_t first, size_t end, const DrawFinish& finish, UINT begin_mark, UINT end_mark);


    ComPtr<ID3D12QueryHeap> query_heap_;
    ComPtr<ID3D12Resource> query_read_;
    Query queries_[kQueryCount];
    uint32_t open_queries_ = 0;  // a query begun and ended in one command list keeps batches whole

    ComPtr<ID3D12QueryHeap> gpu_timing_heap_;
    ComPtr<ID3D12Resource> gpu_timing_read_;
    GpuTimingSlot gpu_timing_[kFrames];
    uint64_t gpu_timing_frequency_ = 0;
    bool gpu_timing_failed_ = false;
    hitch::Recorder hitches_;
    BatchTiming batch_timing_;
    SerialTiming serial_timing_;
    bool compact_shader_io_ = false;
    bool combined_renderer_ = false;
    bool pair_world_resolves_ = false;
    uint64_t paired_resolves_ = 0, separate_resolves_ = 0;
    bool compare_shader_io_ = false;
    bool use_contained_uploads_ = false, compare_contained_uploads_ = false;
    bool use_lane_vertex_ = false, compare_lane_vertex_ = false;
    uint32_t lane_vertex_reports_ = 0;
    uint64_t lane_vertex_epoch_ = 0;

    ComPtr<ID3D12QueryHeap> extended_query_heap_;
    ComPtr<ID3D12Resource> extended_query_read_;
    OcclusionQueries extended_queries_{kQueryCount / 2};
    bool extended_query_failed_ = false;
    uint64_t retired_query_fence_ = 0;
    void RejectExtended(QueryStatus status, const char* reason);
    void RetireExtended();

    std::chrono::steady_clock::time_point fps_start_ = std::chrono::steady_clock::now();
    uint32_t fps_frames_ = 0;
    double fps_ = 0;

};

D3D12Backend::~D3D12Backend() {
    pipeline_writer_.reset();  // drain every accepted record before closing the cache or device
    if (copy_request_) CloseHandle(copy_request_);
    if (ahead_enabled_) CloseHandle(ahead_enabled_);
    if (small_city_bypass_) CloseHandle(small_city_bypass_);
    if (shadow_bypass_) CloseHandle(shadow_bypass_);
    if (lifetime_request_) CloseHandle(lifetime_request_);
    if (sparse_write_stop_) CloseHandle(sparse_write_stop_);
    if (sparse_survey_request_) CloseHandle(sparse_survey_request_);
    ready_uploads_.reset();  // finish speculative creation before device teardown
    ready_serial_uploads_.reset();
    if (started_) {
        Submit(true);
        std::lock_guard lock(app::UiLock());
        DetachUiTextures(*this);
        ImGui_ImplDX12_Shutdown();
    }
    if (event_) CloseHandle(event_);
    if (cap_) {
        std::fprintf(cap_, "capture aborted before presentation; pixel history incomplete\n");
        std::fclose(cap_);
    }
}

uint64_t BatchStamp() {
    FILETIME stamp;
    GetSystemTimePreciseAsFileTime(&stamp);
    return (uint64_t(stamp.dwHighDateTime) << 32) | stamp.dwLowDateTime;
}

// Return to the normal path after 16 two-second windows.
void D3D12Backend::AdvanceBatchCopies() {
    if (!measure_copies_ && WaitForSingleObject(copy_request_, 0) != WAIT_OBJECT_0) {
        if (ahead_enabled_) {
            const bool enabled = WaitForSingleObject(ahead_enabled_, 0) == WAIT_OBJECT_0;
            if (std::exchange(decode_ahead_, enabled) != enabled)
                LOGR("D3D12: state overlap enabled=%u", unsigned(enabled));
        }
        return;
    }
    copy_submission_ = 0;
    const auto now = std::chrono::steady_clock::now();
    if (measure_copies_) {
        ++copy_frames_;
        if (now - copy_start_ < std::chrono::seconds(2)) return;
    }
    const uint64_t utc = BatchStamp();
    if (!measure_copies_) {
        submission_count_ = 0;
        LOGR("Batch copy begin filetime=%llu", utc);
        copy_window_ = 0;
    } else {
        LOGR("Batch copy window=%u on=%u frames=%u draws=%llu written=%llu eligible=%llu drained=%llu record_ms=%.3f peak_bytes=%llu recut_groups=%llu ahead_groups=%llu ahead_ms=%.3f filetime=%llu",
             copy_window_, unsigned(distribute_copies_ || upload_cuts_ || fast_quads_ || decode_ahead_),
             copy_frames_, copy_totals_.draws, copy_totals_.written,
             copy_totals_.eligible, copy_totals_.drained, copy_totals_.record_ms, copy_totals_.peak_bytes,
             copy_totals_.recut_groups, copy_totals_.ahead_groups, copy_totals_.ahead_ms, utc);
        // CPU submission ordinals include serial lists. Driver packet boundaries can differ.
        for (size_t i = 0; i < copy_early_.size(); ++i) {
            const auto& g = copy_early_[i];
            if (g.draws)
                LOGR("Batch copy detail window=%u submission=%zu draws=%llu written=%llu eligible=%llu drained=%llu record_ms=%.3f",
                     copy_window_, i + 1, g.draws, g.written, g.eligible, g.drained, g.record_ms);
        }
        ++copy_window_;
    }
    copy_start_ = now;
    copy_totals_ = {};
    copy_early_ = {};
    copy_frames_ = 0;
    measure_copies_ = copy_window_ < 16;
    // ABBA BAAB counterbalances gradual traffic and daylight changes.
    const bool on = measure_copies_ && ((0x96u >> (copy_window_ % 8)) & 1u);
    distribute_copies_ = on && bool(batch_copies_);
    upload_cuts_ = on && compare_upload_cuts_;
    fast_quads_ = on && compare_quads_;
    decode_ahead_ = on && compare_ahead_;
    if (submissions_ && !measure_copies_) {
        const auto file = app::ExeDir() / "logs" / ("submissions-" + std::to_string(utc) + ".bin");
        std::ofstream out(file, std::ios::binary);
        out.write(reinterpret_cast<const char*>(submissions_.get()), submission_count_ * sizeof(submissions_[0]));
        out.close();
        LOGR("Batch submissions stamp=%llu records=%zu full=%u saved=%u",
             utc, submission_count_, unsigned(submission_count_ == kSubmissionLimit), unsigned(out.good()));
    }
}

void D3D12Backend::InitCityPool() {
    // The capture cache also reads stored bytes on the CPU. Never use write-combined pages here.
    struct Storage final : gpu::MappedCaptures::Block {
        ComPtr<ID3D12Resource> buffer;
        ~Storage() { if (data) buffer->Unmap(0, nullptr); }
    };
    const uint64_t bytes = (xenos::texture_source.load(std::memory_order_acquire) ? 64ull : 16ull) << 20;
    const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                                     D3D12_MEMORY_POOL_L0, 1, 1};
    const auto desc = BufferDesc(bytes);
    try {
        while (city_pool_.Count() < gpu::MappedCaptures::kCapacity) {
            MEMORYSTATUSEX memory{sizeof(MEMORYSTATUSEX)};
            if (!GlobalMemoryStatusEx(&memory) || std::min(memory.ullAvailPageFile, memory.ullAvailPhys) < (1ull << 30) + bytes) break;
            auto block = std::make_shared<Storage>();
            if (FAILED(dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                       D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&block->buffer))) ||
                FAILED(block->buffer->Map(0, nullptr, reinterpret_cast<void**>(&block->data)))) break;
            block->capacity = bytes;
            block->tail_padding = 12;
            block->resource = block->buffer.Get();
            if (!city_pool_.Add(std::move(block))) break;
        }
    } catch (const std::bad_alloc&) { /* Captures fall back to the ordinary CPU arena. */ }
    // Reserve at least half the pool for retirement and ordinary tile uploads.
    city_pool_.allow_static = city_pool_.Count() >= 8;
    const char* city_mode = std::getenv("XEX_SMALL_CITY");
    if (city_pool_.allow_static && app::kGame.world_layout) {
        compare36_ = city_mode && !std::strcmp(city_mode, "compare36");
        if (compare36_ || (city_mode && !std::strcmp(city_mode, "compare"))) {
            wchar_t name[96];
            swprintf_s(name, L"Local\\XEXRecomp.SmallCityBypass.%lu", GetCurrentProcessId());
            small_city_bypass_ = CreateEventW(nullptr, TRUE, FALSE, name);
        }
        city36_ = !city_mode || !*city_mode || !std::strcmp(city_mode, "wide") || (compare36_ && small_city_bypass_);
        small_city_ = city36_ || compare36_ || small_city_bypass_ || (city_mode && !std::strcmp(city_mode, "1"));
        if (small_city_) LOGR("D3D12: small city mapping compare=%u", unsigned(!!small_city_bypass_));
        city_pool_.map_city_streams = city36_ && city_pool_.full_static_pool && bytes == (64ull << 20);
        // A dense skyline can exhaust the workers' shares with thousands of
        // draws left. Serial fallback also loses the mapped vertex bindings.
        // Partition the same heap once, before any worker records a draw.
        if (city_pool_.map_city_streams) {
            constexpr uint32_t render = kViewsPerFrame / 4;
            constexpr uint32_t batch = (kViewsPerFrame - render) / (kLanes - 1);
            static_assert(render >= kDrawViews && batch >= kDrawViews);
            lanes_[0]->view_count = render;
            for (uint32_t i = 1; i < kLanes; ++i) {
                lanes_[i]->view_base = render + (i - 1) * batch;
                lanes_[i]->view_count = batch;
            }
        }
    }
    const char* shadow = std::getenv("XEX_STATIC_SHADOW");
    if (shadow && city_pool_.Count() == gpu::MappedCaptures::kCapacity && app::kGame.shadow_map_side &&
        (!std::strcmp(shadow, "compare") || !std::strcmp(shadow, "1")) && city_pool_.EnableShadowViews()) {
        if (!std::strcmp(shadow, "compare")) {
            wchar_t name[96];
            swprintf_s(name, L"Local\\XEXRecomp.StaticShadowBypass.%lu", GetCurrentProcessId());
            shadow_bypass_ = CreateEventW(nullptr, TRUE, FALSE, name);
        }
        shadow_views_ = shadow_bypass_ || !std::strcmp(shadow, "1");
        LOGR("D3D12: protected shadows enabled=%u compare=%u", unsigned(shadow_views_), unsigned(!!shadow_bypass_));
    }
    LOGR("D3D12: mapped city capture capacity %zu MiB", city_pool_.Count() * size_t(bytes >> 20));
}

bool D3D12Backend::Init(uint32_t width, uint32_t height) {
    const char* combined = std::getenv("XEX_RENDER_COMBINED");
    combined_renderer_ = combined && *combined ? !std::strcmp(combined, "1") : app::kGame.world_layout != nullptr;
    const char* pairs = std::getenv("XEX_WORLD_RESOLVE_PAIR");
    pair_world_resolves_ = combined_renderer_ && app::kGame.world_layout &&
                           (!pairs || !*pairs || !std::strcmp(pairs, "1"));
    if (combined_renderer_) LOGR("D3D12: combined city renderer enabled");
    const char* strip16 = std::getenv("XEX_NATIVE_STRIP16");
    native_strip16_ = strip16 && *strip16 ? std::strcmp(strip16, "1") == 0 : app::kGame.native_strip16;
    if (native_strip16_) LOGR("D3D12: native R16 uploads enabled for restart-enabled guest strips");
    const char* shader_io = std::getenv("XEX_WORLD_SHADER_IO");
    compare_shader_io_ = diag::Perf() && shader_io && std::strcmp(shader_io, "compare") == 0;
    compact_shader_io_ = shader_io && std::strcmp(shader_io, "1") == 0;
    if (compare_shader_io_) LOGR("Shader I/O comparison frame=0 compact=0");
    const char* contained = std::getenv("XEX_CONTAINED_VERTEX_UPLOAD");
    const char* lane_vertex = std::getenv("XEX_LANE_VERTEX_REUSE");
    use_lane_vertex_ = lane_vertex && std::strcmp(lane_vertex, "1") == 0;
    compare_lane_vertex_ = diag::Perf() && lane_vertex && std::strcmp(lane_vertex, "compare") == 0;
    if (use_lane_vertex_ || compare_lane_vertex_) {
        for (size_t i = 1; i < lanes_.size(); ++i) {
            lanes_[i]->lane_uploads.reset(new (std::nothrow) LaneVertexUploads);
            if (!lanes_[i]->lane_uploads) {
                for (auto& lane : lanes_) lane->lane_uploads.reset();
                use_lane_vertex_ = compare_lane_vertex_ = false;
                LOGR("D3D12: worker-local vertex reuse unavailable: metadata allocation failed");
                break;
            }
        }
        if (lanes_[1]->lane_uploads) LOGR("D3D12: worker-local immutable vertex reuse enabled=%u compare=%u",
                                         unsigned(use_lane_vertex_), unsigned(compare_lane_vertex_));
    }
    compare_contained_uploads_ = diag::Perf() && contained && std::strcmp(contained, "compare") == 0;
    use_contained_uploads_ = contained && std::strcmp(contained, "1") == 0;
    if (use_contained_uploads_ || compare_contained_uploads_) {
        for (auto& lane : lanes_) {
            lane->contained_uploads.reset(new (std::nothrow) ContainedUploads);
            if (!lane->contained_uploads) {
                use_contained_uploads_ = compare_contained_uploads_ = false;
                for (auto& allocated : lanes_) allocated->contained_uploads.reset();
                LOGR("Contained vertex uploads unavailable: optional metadata allocation failed");
                break;
            }
        }
        if (lanes_[0]->contained_uploads)
            LOGR("Contained vertex upload: enabled=%u frame=0 compare=%u", unsigned(use_contained_uploads_),
                 unsigned(compare_contained_uploads_));
    }
    char balance[2] = {};
    const char* wide = std::getenv("XEX_TILED_BATCH");
    wide_tiles_ = wide && std::strcmp(wide, "1") == 0;
    compare_wide_tiles_ = diag::Perf() && wide && std::strcmp(wide, "compare") == 0;
    if (wide_tiles_ || compare_wide_tiles_)
        LOGR("D3D12: ordered tiled batch epoch 0 enabled=%u next frame 0", unsigned(wide_tiles_));
    batch_balance_ = GetEnvironmentVariableA("XEX_BATCH_BALANCE", balance, sizeof(balance)) == 1 && balance[0] == '1';
    char parent_probe[2] = {};
    if (diag::Perf() && GetEnvironmentVariableA("XEX_PARENT_UPLOAD_PROBE", parent_probe, sizeof(parent_probe)) == 1 && parent_probe[0] == '1') {
        parent_upload_probe_.reset(new (std::nothrow) ParentUploadProbe);
        if (parent_upload_probe_) {
            static_assert(kLanes == ParentUploadProbe::kLanes);
            for (size_t i = 1; i < lanes_.size(); ++i) lanes_[i]->parent_probe = &parent_upload_probe_->lanes[i];
            LOGR("Parent upload probe enabled: metadata only, deterministic 1/64 parents, bounded prior-join/same-resource estimate");
        } else LOGR("Parent upload probe disabled: optional metadata allocation failed");
    }
    const char* sparse = std::getenv("XEX_SPARSE_UPLOAD_PROBE");
    if (sparse && std::strcmp(sparse, "1") == 0) {
        sparse_upload_probe_.reset(new (std::nothrow) std::array<SparseUploadLane, kLanes>{});
        if (sparse_upload_probe_) {
            for (size_t i = 1; i < lanes_.size(); ++i) lanes_[i]->sparse_probe = &(*sparse_upload_probe_)[i];
            LOGR("Sparse vertex upload probe enabled: 28-byte strip layout, 4 KiB to 2 MiB, "
                 "4096 indices/draw, 32768 indices/worker/present, 60-present totals");
        } else LOGR("Sparse vertex upload probe disabled: optional counter allocation failed");
    }
    const char* elision = std::getenv("XEX_SPARSE_WRITE_ELISION");
    if (elision && (std::strcmp(elision, "compare") == 0 || std::strcmp(elision, "1") == 0)) {
        auto requested = [](const char* name) {
            const char* value = std::getenv(name);
            return value && *value && std::strcmp(value, "0") != 0;
        };
        if (diag::Perf() || sparse_upload_probe_ || parent_upload_probe_ || !native_strip16_ ||
            requested("XEX_LANE_VERTEX_REUSE") || requested("XEX_TILED_BATCH") ||
            requested("XEX_SHARED_DEPTH_NORMAL") || requested("XEX_CONTAINED_VERTEX_UPLOAD") ||
            requested("XEX_UPLOAD_WRITE_BACK") || requested("XEX_GEOMETRY_TRIAL")) {
            LOGR("Sparse write elision unavailable: requires the ordinary 512 draw path and isolated counters");
        } else {
            wchar_t name[96];
            swprintf_s(name, L"Local\\XEXRecomp.SparseWriteStop.%lu", GetCurrentProcessId());
            sparse_write_stop_ = CreateEventW(nullptr, TRUE, FALSE, name);
            swprintf_s(name, L"Local\\XEXRecomp.SparseWriteSurvey.%lu", GetCurrentProcessId());
            sparse_survey_request_ = CreateEventW(nullptr, FALSE, FALSE, name);
            if (sparse_write_stop_ && sparse_survey_request_)
                sparse_writes_.reset(new (std::nothrow) std::array<SparseWriteLane, kLanes>{});
            if (sparse_writes_) {
                compare_sparse_writes_ = std::strcmp(elision, "compare") == 0;
                for (size_t i = 1; i < lanes_.size(); ++i)
                    lanes_[i]->sparse_writes = compare_sparse_writes_ ? nullptr : &(*sparse_writes_)[i];
                LOGR("Sparse write elision: enabled=%u compare=%u epoch_presents=240 report_presents=60 pid=%lu",
                     unsigned(!compare_sparse_writes_), unsigned(compare_sparse_writes_), GetCurrentProcessId());
            } else LOGR("Sparse write elision unavailable: counter or stop event allocation failed");
        }
    }
    const char* life = std::getenv("XEX_SPARSE_LIFETIME");
    if (life && !std::strcmp(life, "1") && !sparse_upload_probe_ && !sparse_writes_ && !diag::Perf() &&
        !use_lane_vertex_ && !use_contained_uploads_ && !wide_tiles_ && native_strip16_) {
        wchar_t event_name[96];
        swprintf_s(event_name, L"Local\\XEXRecomp.SparseLifetime.%lu", GetCurrentProcessId());
        lifetime_request_ = CreateEventW(nullptr, FALSE, FALSE, event_name);
        if (lifetime_request_) LOGR("Sparse lifetime recorder armed pid=%lu", GetCurrentProcessId());
    }
    const char* copies = std::getenv("XEX_BATCH_VERTEX_COPIES");
    if ((!copies || !*copies) && combined_renderer_ && app::kGame.world_layout) copies = "ahead";
    const bool compare_cuts = copies && !std::strcmp(copies, "cuts-compare") && !batch_balance_ && !wide_tiles_ &&
                              !compare_wide_tiles_;
    const bool compare_quads = copies && !std::strcmp(copies, "quads-compare") && !batch_balance_ && !wide_tiles_ &&
                               !compare_wide_tiles_;
    const bool ahead = copies && (!std::strcmp(copies, "ahead-compare") || !std::strcmp(copies, "ahead")) &&
                       !batch_balance_ && !wide_tiles_ && !compare_wide_tiles_;
    if (copies && (!std::strcmp(copies, "1") || !std::strcmp(copies, "compare") || compare_cuts || compare_quads || ahead) &&
        !use_lane_vertex_ && !compare_lane_vertex_ && !use_contained_uploads_ && !compare_contained_uploads_ &&
        !sparse_upload_probe_ && !sparse_writes_ && !parent_upload_probe_ && !lifetime_request_) {
        compare_upload_cuts_ = compare_cuts;
        compare_quads_ = compare_quads;
        compare_ahead_ = ahead && !std::strcmp(copies, "ahead-compare");
        decode_ahead_ = ahead && !compare_ahead_;
        if (compare_quads || compare_ahead_) submissions_.reset(new (std::nothrow) BatchVertexCopies::Submission[kSubmissionLimit]);
        else if (!compare_cuts && !ahead) batch_copies_.reset(new (std::nothrow) BatchVertexCopies);
        if (compare_cuts || compare_quads || compare_ahead_ || (batch_copies_ && !std::strcmp(copies, "compare"))) {
            wchar_t name[96];
            swprintf_s(name, L"Local\\XEXRecomp.BatchCopies.%lu", GetCurrentProcessId());
            copy_request_ = CreateEventW(nullptr, FALSE, FALSE, name);
            if (compare_ahead_ && copy_request_) {
                swprintf_s(name, L"Local\\XEXRecomp.StateOverlap.%lu", GetCurrentProcessId());
                ahead_enabled_ = CreateEventW(nullptr, TRUE, FALSE, name);
            }
        } else if (batch_copies_) distribute_copies_ = true;
        LOGR("Batch vertex copies: enabled=%u compare=%u pid=%lu", unsigned(distribute_copies_),
             unsigned(copy_request_ != nullptr), GetCurrentProcessId());
        if (compare_cuts && copy_request_) LOGR("Upload cut comparison armed: direct copies in both modes");
        if (compare_quads && copy_request_) LOGR("Quad index comparison armed: submission trace=%u", unsigned(bool(submissions_)));
        if (ahead && copy_request_) LOGR("State overlap comparison armed: submission trace=%u", unsigned(bool(submissions_)));
        if (decode_ahead_) LOGR("D3D12: state overlap enabled=1");
    }
    guest_w_ = width;
    guest_h_ = height;
    if (!CreateDevice() || !CreateSwapChain()) return false;
    if (!CreateHeaps()) return false;
    if (!CreateRootSignature()) return false;
    CreateFrames();
    const char* ready = std::getenv("XEX_READY_UPLOAD_CHUNKS");
    const char* write_back = std::getenv("XEX_UPLOAD_WRITE_BACK");
    const bool prepare_uploads = ready && *ready ? std::strcmp(ready, "1") == 0 : app::kGame.prepare_worker_uploads;
    if (prepare_uploads && !(write_back && std::strcmp(write_back, "1") == 0)) {
        try {
            MEMORYSTATUSEX memory{};
            memory.dwLength = sizeof(memory);
            uint64_t available = GlobalMemoryStatusEx(&memory) ? std::min(memory.ullAvailPhys, memory.ullAvailPageFile) : 0;
            // Up to one sixteenth of available physical/commit headroom, in 32 MiB units.
            // The city trace exhausted four worker buffers and also grew 96 MiB rings on the render thread.
            size_t units = size_t(std::min<uint64_t>(15, available / (16 * kLaneChunk)));
            const char* burst = std::getenv("XEX_PREWARM_UPLOAD_BURSTS");
            if (!app::kGame.prepare_worker_uploads || (burst && std::strcmp(burst, "0") == 0))
                units = std::min<size_t>(units, 4);
            const bool prepare_serial = units >= 7;
            const size_t workers = units - (prepare_serial ? kUploadSize / kLaneChunk : 0);
            if (workers) ready_uploads_ = CreateReadyUploadPool(dev_, kLaneChunk, workers);
            if (prepare_serial) ready_serial_uploads_ = CreateReadyUploadPool(dev_, kUploadSize, 1);
            LOGR("D3D12: ready upload reserve up to %zu worker buffers of 32 MiB and %u serial buffers of 96 MiB",
                 workers, unsigned(prepare_serial));
        } catch (const std::system_error&) { LOGR("D3D12: ready upload worker unavailable"); }
        catch (const std::bad_alloc&) { LOGR("D3D12: ready upload queue unavailable"); }
    }
    // These sparse queue queries report independently of the per-draw CPU counters.
    const char* pass_timing = std::getenv("XEX_GPU_BATCH_TIMING");
    if (pass_timing && std::strcmp(pass_timing, "1") == 0)
        batch_timing_.Init(dev_.Get(), queue_.Get());
    const char* serial_timing = std::getenv("XEX_GPU_SERIAL_TIMING");
    if (serial_timing && std::strcmp(serial_timing, "1") == 0)
        serial_timing_.Init(dev_.Get(), queue_.Get());
    const char* prepare_shaders = std::getenv("XEX_PREWARM_SHADERS");
    if (!prepare_shaders || std::strcmp(prepare_shaders, "0") != 0) {
        const auto start = std::chrono::steady_clock::now();
        size_t learned = 0;
        try {
            variant_warmup_.Open(app::ExeDir() / "cache" / "d3d12-variants-v1.bin");
            learned = variant_warmup_.Count();
            if (combined_renderer_ && !compact_shader_io_ && !g_extension && !g_shader_hooks &&
                app::kGame.seed_shader_variants)
                app::kGame.seed_shader_variants(variant_warmup_);
            if (variant_warmup_.Count() && app::kGame.prewarm_shader_archives) {
                app::kGame.prewarm_shader_archives([this](bool vertex, const uint32_t* code, size_t words) {
                    WarmShaderArchiveEntry(vertex, code, words);
                });
                BuildArchiveVariants(!g_extension && !g_shader_hooks);
            }
        }
        catch (const std::bad_alloc&) { LOGR("D3D12: shader warmup metadata allocation failed"); }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
        LOGR("D3D12: prepared %zu observed guest shader variants from archives at startup, %zu learned recipes, %zu title hints in %lld ms",
             warmed_variants_, learned, variant_warmup_.Count() - learned, static_cast<long long>(elapsed.count()));
    }
    LoadPipelineCache();
    if (pipeline_cache_.is_open()) {
        try {
            pipeline_writer_ = std::make_unique<PipelineCacheWriter<BuiltPipeline>>(
                [this](const BuiltPipeline& b) { WritePipeline(b); });
        } catch (const std::system_error&) {
            LOGR("D3D12: pipeline cache worker unavailable, using synchronous writes");
        } catch (const std::bad_alloc&) {
            LOGR("D3D12: pipeline cache queue allocation failed, using synchronous writes");
        }
    }
    {
        std::lock_guard lock(app::UiLock());
        if (!ImGui_ImplDX12_Init(dev_.Get(), kFrames, kSwapFormat, ui_heap_.Get(),
                                 ui_heap_->GetCPUDescriptorHandleForHeapStart(),
                                 ui_heap_->GetGPUDescriptorHandleForHeapStart())) return false;
    }
    presentation_.BeginFrame();
    scale_ = app::D3D12RenderScale(guest_h_, {swap_w_, swap_h_});
    shadow_side_ = app::kGame.shadow_resolution ? app::kGame.shadow_resolution() : 0;
    msaa_set_ = app::Get().msaa;
    msaa_ = Samples(msaa_set_);
    WarmResolvePipelines();
    ext_ = g_extension.get();
    if (ext_) {
        ext_->Settings();
        ext_->Reset(*this);
    }
    Begin();
    BeginGpuTiming();
    batch_timing_.Begin(frame_);
    serial_timing_.Begin(frame_, !ext_ && !cap_);
    LOGR("D3D12: %ux%u title, %ux%u window, render scale %.3f", width, height, swap_w_, swap_h_, scale_);
    if (batch_balance_) LOGR("D3D12: bounded contiguous cost balancing enabled");
    if (combined_renderer_ && !ext_ && !use_lane_vertex_ && !use_contained_uploads_ && !lifetime_ &&
        !sparse_writes_ && !sparse_upload_probe_ && !parent_upload_probe_) InitCityPool();
    started_ = true;
    return true;
}

bool D3D12Backend::CreateDevice() {
    if (diag::kDebug && GetEnvironmentVariableW(L"XEX_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
    }
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) return false;
    // the dedicated GPU first on hybrid laptops
    ComPtr<IDXGIFactory6> f6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory_.As(&f6))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))) &&
        FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_)))) {
        LOGE("D3D12: no device");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter) adapter->GetDesc1(&ad);
    LOGR("D3D12 adapter: %ls", adapter ? ad.Description : L"default");
    const char* shared = std::getenv("XEX_SHARED_DEPTH_NORMAL");
    layered_compare_ = shared && std::strcmp(shared, "compare") == 0;
    if (layered_compare_ || (shared && std::strcmp(shared, "1") == 0)) {
        D3D12_FEATURE_DATA_D3D12_OPTIONS3 caps{};
        if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3, &caps, sizeof(caps))) &&
            caps.ViewInstancingTier != D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED) {
            dev_.As(&layered_device_);
        }
        LOGR("D3D12: shared depth/normal geometry %s (view instancing tier %u)",
             layered_device_ ? "available" : "unavailable", uint32_t(caps.ViewInstancingTier));
        if (layered_device_ && layered_compare_) LOGR("Shared depth/normal comparison next_present=0 enabled=1");
    }
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
    ComPtr<IDXGIFactory5> f5;
    BOOL tear = FALSE;
    if (SUCCEEDED(factory_.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    tearing_ = tear;
    return true;
}

bool D3D12Backend::CreateSwapChain() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    GetClientRect(hwnd, &rc);
    swap_w_ = std::max<LONG>(rc.right - rc.left, 1);
    swap_h_ = std::max<LONG>(rc.bottom - rc.top, 1);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = swap_w_;
    sd.Height = swap_h_;
    sd.Format = kSwapFormat;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1))) {
        LOGE("D3D12: no swap chain");
        return false;
    }
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    sc1.As(&swap_);
    for (int i = 0; i < kFrames; i++) swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
    return true;
}

bool D3D12Backend::CreateHeaps() {
    auto make = [&](D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& out) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = t;
        hd.NumDescriptors = n;
        hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        const HRESULT hr = dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
        if (FAILED(hr) || !out) {
            LOGE("D3D12: descriptor heap type %u count %u failed %08X", unsigned(t), n, unsigned(hr));
            return 0u;
        }
        return dev_->GetDescriptorHandleIncrementSize(t);
    };
    view_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewsPerFrame * kFrames, true, view_heap_);
    if (!view_inc_) return false;
    for (auto& heap : sampler_heaps_) {
        sampler_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerCount, true, heap);
        if (!sampler_inc_) return false;
    }
    sampler_heap_ = sampler_heaps_[0];
    // every slot holds a sampler, as draws index the whole heap
    D3D12_SAMPLER_DESC fill{};
    fill.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    fill.AddressU = fill.AddressV = fill.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    fill.MaxLOD = D3D12_FLOAT32_MAX;
    for (auto& heap : sampler_heaps_) {
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < kSamplerCount; i++) dev_->CreateSampler(&fill, {cpu.ptr + SIZE_T(i) * sampler_inc_});
    }
    rtv_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kNullRtv + 1, false, rtv_heap_);
    dsv_inc_ = make(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvCount, false, dsv_heap_);
    if (!rtv_inc_ || !dsv_inc_ ||
        !make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kUiTextures, true, ui_heap_) ||
        !make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kPsTextures + kFrames, false, copy_heap_) ||
        !make(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kTextureViews, false, texture_view_heap_)) return false;
    view_cpu_ = view_heap_->GetCPUDescriptorHandleForHeapStart();
    view_gpu_ = view_heap_->GetGPUDescriptorHandleForHeapStart();
    copy_cpu_ = copy_heap_->GetCPUDescriptorHandleForHeapStart();
    texture_cpu_ = texture_view_heap_->GetCPUDescriptorHandleForHeapStart();
    rtv_cpu_ = rtv_heap_->GetCPUDescriptorHandleForHeapStart();
    dsv_cpu_ = dsv_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC nv{};
    nv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    nv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    nv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nv.Texture2D.MipLevels = 1;
    for (uint32_t i = 0; i < kPsTextures; i++) dev_->CreateShaderResourceView(nullptr, &nv, CopyView(i));
    for (uint32_t i = kRtvCount; i-- > 0;) free_rtv_.push_back(i);
    for (uint32_t i = kDsvCount; i-- > 0;) free_dsv_.push_back(i);
    for (int i = 0; i < kFrames; i++) dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Rtv(kRtvCount + i));
    D3D12_RENDER_TARGET_VIEW_DESC null{};
    null.Format = kNullRtvFormat;
    null.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev_->CreateRenderTargetView(nullptr, &null, Rtv(kNullRtv));
    return true;
}

// b0 to b3 as root constant buffers, textures/samplers per stage, and a separate bounded raw vertex view
bool D3D12Backend::CreateRootSignature() {
    D3D12_DESCRIPTOR_RANGE vertices{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 1, 0};
    D3D12_DESCRIPTOR_RANGE vs_views{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kVsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE ps_views{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kPsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE vs_samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kVsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE ps_samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kPsTextures, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE heap_samplers{D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, kSamplerCount, 0, 1, 0};

    D3D12_ROOT_PARAMETER p[kRootCount] = {};
    auto cbv = [&](uint32_t i, uint32_t reg, D3D12_SHADER_VISIBILITY vis) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        p[i].Descriptor.ShaderRegister = reg;
        p[i].ShaderVisibility = vis;
    };
    auto table = [&](uint32_t i, const D3D12_DESCRIPTOR_RANGE* r, uint32_t n, D3D12_SHADER_VISIBILITY vis) {
        p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[i].DescriptorTable.NumDescriptorRanges = n;
        p[i].DescriptorTable.pDescriptorRanges = r;
        p[i].ShaderVisibility = vis;
    };
    cbv(kRootVsConsts, 0, D3D12_SHADER_VISIBILITY_VERTEX);
    cbv(kRootPsConsts, 0, D3D12_SHADER_VISIBILITY_PIXEL);
    cbv(kRootFlow, 1, D3D12_SHADER_VISIBILITY_ALL);
    cbv(kRootDraw, 2, D3D12_SHADER_VISIBILITY_ALL);
    cbv(kRootFetch, 3, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootVsViews, &vs_views, 1, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootPsViews, &ps_views, 1, D3D12_SHADER_VISIBILITY_PIXEL);
    table(kRootVsSamplers, &vs_samplers, 1, D3D12_SHADER_VISIBILITY_VERTEX);
    table(kRootPsSamplers, &ps_samplers, 1, D3D12_SHADER_VISIBILITY_PIXEL);
    table(kRootSamplerHeap, &heap_samplers, 1, D3D12_SHADER_VISIBILITY_ALL);
    table(kRootVertices, &vertices, 1, D3D12_SHADER_VISIBILITY_VERTEX);

    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = kRootCount;
    rsd.pParameters = p;
    ComPtr<ID3DBlob> blob;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        LOGE("D3D12: root signature: %s", err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        return false;
    }
    return SUCCEEDED(dev_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                               IID_PPV_ARGS(&root_)));
}

void D3D12Backend::CreateFrames() {
    for (int i = 0; i < kFrames; i++) {
        Frame& f = frames_[i];
        dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        UploadChunks& ring = lanes_[0]->rings[i];
        ring.list.push_back(MakeChunk(dev_.Get(), kUploadSize));
        D3D12_SHADER_RESOURCE_VIEW_DESC raw = RawView(ring.list[0].size);
        dev_->CreateShaderResourceView(ring.list[0].res.Get(), &raw, CopyView(kPsTextures + i));
    }
    dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    latency_fence_ = std::make_shared<FenceWaiter>(fence_);
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&L().cl));
    for (size_t l = 1; l < lanes_.size(); l++) {
        Lane& lane = *lanes_[l];
        for (auto& alloc : lane.allocs) {
            dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
        }
        ID3D12CommandAllocator* first = lane.allocs[0].Get();
        dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, first, nullptr, IID_PPV_ARGS(&lane.cl));
        lane.cl->Close();
    }

    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueryCount, 0};
    dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&query_heap_));
    D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = BufferDesc(kQueryCount * sizeof(uint64_t));
    dev_->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&query_read_));
    CreateGpuTiming();
}

// Opt-in timestamps observe the existing direct queue. They never submit or wait for work.
void D3D12Backend::CreateGpuTiming() {
    if (!diag::Perf() && !hitch::enabled) return;
    if (hitch::enabled) LOGR("Hitch trace enabled: active DXGI cadence and spikes >=14 ms and >=1.5x recent cadence");
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, kFrames * 2, 0};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = BufferDesc(kFrames * 2 * sizeof(uint64_t));
    if (FAILED(queue_->GetTimestampFrequency(&gpu_timing_frequency_)) || !gpu_timing_frequency_ ||
        FAILED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&gpu_timing_heap_))) ||
        FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, IID_PPV_ARGS(&gpu_timing_read_)))) {
        gpu_timing_heap_.Reset();
        gpu_timing_read_.Reset();
        FailGpuTiming("resource creation/frequency unavailable");
    }
}

void D3D12Backend::FailGpuTiming(const char* reason) {
    if (!std::exchange(gpu_timing_failed_, true)) LOGR("D3D12: GPU queue timing disabled: %s", reason);
    // Queued commands may still reference the resources; keep them until backend teardown.
}

void D3D12Backend::BeginGpuTiming() {
    if (!gpu_timing_heap_ || gpu_timing_failed_) return;
    if (!diag::Perf() && !hitch::Active()) return;
    if (Lost()) { FailGpuTiming("device lost"); return; }
    const uint32_t i = uint32_t(frame_ % kFrames);
    GpuTimingSlot& slot = gpu_timing_[i];
    if (slot.open) return;
    if (slot.fence) { ++g_perf.gpu_skipped; return; }
    L().cl->EndQuery(gpu_timing_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2);
    slot.open = true;
}

void D3D12Backend::EndGpuTiming() {
    if (!gpu_timing_heap_ || gpu_timing_failed_) return;
    if (Lost()) { FailGpuTiming("device lost"); return; }
    const uint32_t i = uint32_t(frame_ % kFrames);
    GpuTimingSlot& slot = gpu_timing_[i];
    if (!slot.open) return;
    L().cl->EndQuery(gpu_timing_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2 + 1);
    L().cl->ResolveQueryData(gpu_timing_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, i * 2, 2,
                           gpu_timing_read_.Get(), i * 2 * sizeof(uint64_t));
    slot.open = false;
    slot.fence = fence_value_ + 1;  // ShowFrame's existing Submit(false) signals this exact value.
}

void D3D12Backend::RetireGpuTiming() {
    if (!gpu_timing_heap_ || gpu_timing_failed_) return;
    const uint64_t completed = fence_->GetCompletedValue();
    if (Lost() || completed == UINT64_MAX) { FailGpuTiming("device lost"); return; }
    for (uint32_t i = 0; i < kFrames; ++i) {
        GpuTimingSlot& slot = gpu_timing_[i];
        if (!slot.fence || slot.fence > completed) continue;
        D3D12_RANGE range{i * 2 * sizeof(uint64_t), (i * 2 + 2) * sizeof(uint64_t)};
        uint64_t* values = nullptr;
        if (FAILED(gpu_timing_read_->Map(0, &range, reinterpret_cast<void**>(&values)))) {
            FailGpuTiming("readback map failed");
            return;
        }
        const uint64_t first = values[i * 2], last = values[i * 2 + 1];
        D3D12_RANGE none{0, 0};
        gpu_timing_read_->Unmap(0, &none);
        const uint64_t hitch_frame = slot.hitch_frame;
        slot = {};
        if (!first || last < first) { ++g_perf.gpu_invalid; continue; }
        const double span = double(last - first) * 1000.0 / double(gpu_timing_frequency_);
        if (hitch_frame) LOGR("Hitch GPU frame=%llu queue_span_ms=%.3f", (unsigned long long)hitch_frame, span);
        if (diag::Perf()) {
            g_perf.gpu_span_ms += span;
            ++g_perf.gpu_samples;
        }
    }
}

std::filesystem::path PipelineCachePath() { return app::ExeDir() / "cache" / "pipelines.bin"; }

std::vector<char> ReadWhole(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) return {};
    std::vector<char> bytes(size_t(f.tellg()));
    f.seekg(0);
    f.read(bytes.data(), std::streamsize(bytes.size()));
    return bytes;
}

// the whole records; at is left past the last
std::vector<CachedPipeline> ParsePipelines(const std::vector<char>& file, size_t& at) {
    std::vector<CachedPipeline> cached;
    while (file.size() - at >= sizeof(PipelineRecord)) {
        PipelineRecord r;
        std::memcpy(&r, &file[at], sizeof(r));
        size_t size = sizeof(r) + size_t(r.vs_size) + r.ps_size + r.blob_size;
        if (file.size() - at < size) break;
        const char* p = file.data() + at + sizeof(r);
        CachedPipeline c{r.key};
        c.vs = {p, r.vs_size};
        if (r.ps_size) c.ps = {p + r.vs_size, r.ps_size};
        if (r.blob_size) c.blob = {p + r.vs_size + r.ps_size, r.blob_size};
        cached.push_back(c);
        at += size;
    }
    return cached;
}

bool PipelineCacheHeader(const std::vector<char>& file, bool& legacy) {
    legacy = false;
    uint32_t header[2]{};
    if (file.size() < sizeof(header)) return false;
    std::memcpy(header, file.data(), sizeof(header));
    if (header[1] != sizeof(PipelineRecord)) return false;
    legacy = header[0] == kLegacyPipelineCacheMagic;
    return legacy || header[0] == kPipelineCacheMagic;
}

// every pipeline earlier runs made is made again before the first frame, so none is made mid game; a driver change
// makes them from the DXIL and writes the file again
void D3D12Backend::LoadPipelineCache() {
    auto start = std::chrono::steady_clock::now();
    std::filesystem::path path = PipelineCachePath();
    std::vector<char> file = ReadWhole(path);
    const uint32_t header[2] = {kPipelineCacheMagic, sizeof(PipelineRecord)};
    size_t at = sizeof(header);
    bool legacy = false;
    bool known = PipelineCacheHeader(file, legacy);
    std::vector<CachedPipeline> cached;
    if (known) cached = ParsePipelines(file, at);
    const size_t stored = cached.size();
    if (native_strip16_) {
        std::unordered_set<uint64_t> keys;
        for (const auto& recipe : cached) keys.insert(Hash64(&recipe.key, sizeof(PipelineKey)));
        for (size_t i = 0; i < stored; ++i) {
            if (cached[i].key.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF) continue;
            auto companion = cached[i];
            companion.key.strip_cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
            if (!keys.insert(Hash64(&companion.key, sizeof(PipelineKey))).second) continue;
            companion.blob = {};  // The shaders match, but the original driver blob has a different strip cut.
            cached.push_back(companion);
        }
    }

    const size_t plain = cached.size();
    if (!packed_variants_.empty()) {
        std::unordered_set<uint64_t> keys;
        for (const auto& recipe : cached) keys.insert(Hash64(&recipe.key, sizeof(PipelineKey)));
        for (size_t i = 0; i < plain; ++i) {
            const auto found = packed_variants_.find(cached[i].key.vs);
            if (found == packed_variants_.end()) continue;
            const auto* vs = &found->second;
            auto companion = cached[i];
            companion.key.vs = vs->key;
            if (!keys.insert(Hash64(&companion.key, sizeof(PipelineKey))).second) continue;
            companion.vs = {vs->dxil.data(), vs->dxil.size()};
            companion.blob = {};
            cached.push_back(companion);
        }
    }
    std::vector<ComPtr<ID3D12PipelineState>> made(cached.size());
    std::atomic<bool> stale = false;
    std::function<void(size_t)> make = [&](size_t i) {
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        FillPipelineDesc(cached[i].key, d);
        d.VS = cached[i].vs;
        d.PS = cached[i].ps;
        // Keep known shader variants across the root-layout change, but never feed the old layout's driver blob.
        if (!legacy) d.CachedPSO = cached[i].blob;
        if (SUCCEEDED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made[i])))) return;
        if (i >= stored) return;  // Trial warmup has no driver blob to retry and cannot invalidate saved recipes.
        stale = true;
        if (!d.CachedPSO.CachedBlobSizeInBytes) return;
        d.CachedPSO = {};
        dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&made[i]));
    };
    pool_.Run(cached.size(), make);

    // a cut off record or a stale blob: written again from what was made
    bool rewrite = !known || legacy || at != file.size() || stale;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    pipeline_cache_.open(path, std::ios::binary | (rewrite ? std::ios::trunc : std::ios::app));
    if (rewrite) pipeline_cache_.write(reinterpret_cast<const char*>(header), sizeof(header));
    size_t count = 0, companions = 0, packed = 0;
    for (size_t i = 0; i < cached.size(); i++) {
        if (!made[i]) continue;
        pipelines_[Hash64(&cached[i].key, sizeof(PipelineKey))] = made[i];
        if (i >= plain) { ++packed; continue; }
        if (i >= stored) { ++companions; continue; }
        if (rewrite) StorePipeline(cached[i].key, cached[i].vs, cached[i].ps, made[i].Get());
        count++;
    }
    auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    LOGR("D3D12: %zu pipelines made from the cache in %lld ms%s", count, static_cast<long long>(took.count()),
         legacy ? ", root layout changed" : stale ? ", driver changed" : "");
    if (native_strip16_) LOGR("D3D12: prewarmed %zu/%zu additional 16-bit strip pipelines", companions, plain - stored);
    if (combined_renderer_) LOGR("D3D12: %zu packed shader keys, prewarmed %zu/%zu additional packed pipelines",
                                 packed_variants_.size(), packed, cached.size() - plain);
}

// flushed per pipeline, so an exit or a crash keeps every one before it
void D3D12Backend::StorePipeline(const PipelineKey& k, D3D12_SHADER_BYTECODE vs, D3D12_SHADER_BYTECODE ps,
                                 ID3D12PipelineState* pso) {
    if (!pipeline_cache_.is_open() || !vs.pShaderBytecode || !vs.BytecodeLength || vs.BytecodeLength > UINT32_MAX ||
        ps.BytecodeLength > UINT32_MAX || (ps.BytecodeLength && !ps.pShaderBytecode)) return;
    ComPtr<ID3DBlob> blob;
    PipelineRecord r{k, uint32_t(vs.BytecodeLength), uint32_t(ps.BytecodeLength)};
    // Driver blobs are optional. The full shader recipe can recreate the pipeline on its own.
    if (SUCCEEDED(pso->GetCachedBlob(&blob)) && blob && blob->GetBufferSize() <= UINT32_MAX && blob->GetBufferPointer())
        r.blob_size = uint32_t(blob->GetBufferSize());
    pipeline_cache_.write(reinterpret_cast<const char*>(&r), sizeof(r));
    pipeline_cache_.write(static_cast<const char*>(vs.pShaderBytecode), std::streamsize(vs.BytecodeLength));
    if (r.ps_size) pipeline_cache_.write(static_cast<const char*>(ps.pShaderBytecode), r.ps_size);
    if (r.blob_size) pipeline_cache_.write(static_cast<const char*>(blob->GetBufferPointer()), r.blob_size);
    pipeline_cache_.flush();
}

bool D3D12Backend::PreparePipelines(std::span<const PipelineInput> inputs) {
    if (!CreateDevice() || !CreateRootSignature()) return false;
    LoadPipelineCache();
    if (!pipeline_cache_.is_open()) return false;
    for (const auto& input : inputs) {
        PipelineKey key;
        static_assert(sizeof(key) - offsetof(PipelineKey, rt_formats) == sizeof(input.state));
        std::memcpy(reinterpret_cast<char*>(&key) + offsetof(PipelineKey, rt_formats), input.state.data(),
                    sizeof(input.state));
        key.vs = Hash64(input.vs.data(), input.vs.size());
        if (!input.ps.empty()) key.ps = Hash64(input.ps.data(), input.ps.size());
        const auto hash = Hash64(&key, sizeof(key));
        if (pipelines_.contains(hash)) continue;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        FillPipelineDesc(key, d);
        d.VS = {input.vs.data(), input.vs.size()};
        d.PS = {input.ps.data(), input.ps.size()};
        ComPtr<ID3D12PipelineState> pso;
        if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return false;
        StorePipeline(key, d.VS, d.PS, pso.Get());
        pipelines_[hash] = std::move(pso);
    }
    LOGR("D3D12: %zu verified pipeline recipes, %zu pipelines total", inputs.size(), pipelines_.size());
    return !inputs.empty() && pipeline_cache_.good();
}

void D3D12Backend::Begin() {
    Rebind();
    Unbind();
}

// a command list just reset: its heaps, root signature and sampler table, and draw state set again from scratch
void D3D12Backend::Rebind() {
    ID3D12DescriptorHeap* heaps[] = {view_heap_.Get(), sampler_heap_.Get()};
    L().cl->SetDescriptorHeaps(2, heaps);
    L().cl->SetGraphicsRootSignature(root_.Get());
    L().cl->SetGraphicsRootDescriptorTable(kRootSamplerHeap, sampler_heap_->GetGPUDescriptorHandleForHeapStart());
    L().binds = {};
}

void D3D12Backend::Submit(bool wait) {
    serial_timing_.Split();
    L().cl->Close();
    ID3D12CommandList* lists[] = {L().cl.Get()};
    if (lifetime_) JoinLifetime();
    latency::Executed();
    const uint64_t ready = measure_copies_ && submissions_ ? BatchStamp() : 0;
    queue_->ExecuteCommandLists(1, lists);
    if (ready && submission_count_ < kSubmissionLimit) {
        auto& row = submissions_[submission_count_++];
        row = {frame_, copy_window_, copy_submission_ + 1, 0, 0, 0, 0, ready, BatchStamp()};
    }
    if (measure_copies_) ++copy_submission_;
    queue_->Signal(fence_.Get(), ++fence_value_);
    Frame& f = CurrentFrame();
    f.fence = fence_value_;
    if (!wait) return;
    WaitFence(fence_value_);
    if (lifetime_) {
        const auto done = fence_->GetCompletedValue();
        if (done == UINT64_MAX || done < fence_value_) lifetime_->tracker.Invalidate();
    }
    f.alloc->Reset();
    f.garbage.clear();
    RecycleUiSlots(f);
    RecycleLanes();
    Recycle(f.texels);
    L().cl->Reset(f.alloc.Get(), nullptr);
    Begin();
    serial_timing_.Resume(L().cl.Get());
}

void D3D12Backend::WaitFence(uint64_t value) {
    if (fence_->GetCompletedValue() >= value) return;
    hitch::Timer timer{hitch::GpuFence};
    fence_->SetEventOnCompletion(value, event_);
    WaitForSingleObject(event_, INFINITE);
}

// where size bytes fit in the ring; a new chunk gets new vertex views and kept uploads
uint64_t D3D12Backend::RingRoom(uint64_t size, uint64_t align) {
    UploadChunks& ring = LaneRing();
    size_t at = ring.at;
    uint64_t offset;
    if (FitsUpload(ring, size, align, offset)) return offset;
    const bool measure = diag::Perf();
    const uint64_t tail = measure && at < ring.list.size() ? ring.list[at].size - ring.list[at].used : 0;
    uint64_t o = Room(dev_.Get(), ring, size, align, L().chunk_size, ready_uploads_.get(), ready_serial_uploads_.get());
    if (ring.at == at) return o;
    if (measure) { ++L().perf.ring_rolls; L().perf.tail_bytes += tail; }
    L().upload_epoch++;
    L().snapshot_storage_epoch++;
    Unbind();
    return o;
}

Alloc D3D12Backend::Upload(uint64_t size, uint64_t align) {
    uint64_t o = RingRoom(size, align);
    return Take(LaneRing(), o, size);
}

Alloc D3D12Backend::UploadTexels(uint64_t size) {
    constexpr uint64_t kAlign = D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT;
    UploadChunks& texels = CurrentFrame().texels;
    uint64_t o = Room(dev_.Get(), texels, size, kAlign, kTexelChunk);
    return Take(texels, o, size);
}

D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::UploadConstants(const void* data, uint32_t size) {
    Alloc a = Upload(size, kCbAlign);
    std::memcpy(a.cpu, data, size);
    if (auto* trace = L().lifetime_events) {
        trace->Write(a.res, a.offset, size);
        trace->ReadRange(a.res, a.offset, size);
    }
    return a.gpu;
}

// host order constants for root: the last draw's upload again while the bytes are the same
D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::HeldConstants(uint32_t root, const void* data, uint32_t size) {
    Lane& lane = L();
    bool same = lane.const_gpu[root] && lane.const_size[root] == size;
    if (same && std::memcmp(lane.const_last[root], data, size) == 0) return lane.const_gpu[root];
    std::memcpy(lane.const_last[root], data, size);
    lane.const_size[root] = size;
    lane.const_gpu[root] = UploadConstants(data, size);
    return lane.const_gpu[root];
}

uint32_t D3D12Backend::AllocViews(uint32_t n) {
    uint32_t& used = L().views[frame_ % kFrames];
    if (used + n > L().view_count && OnRenderThread()) {
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: descriptor ring full within a frame, waiting for the GPU");
        Submit(true);
    } else if (used + n > L().view_count) {
        if (L().lifetime_events) L().lifetime_events->Invalidate();
        // a lane starts its slice over; tables it made early in the frame may still be read
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) LOGR("D3D12: a draw batch ran out of descriptors");
        used = 0;
    }
    uint32_t i = uint32_t(frame_ % kFrames) * kViewsPerFrame + L().view_base + used;
    used += n;
    return i;
}

D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::ViewCpu(uint32_t i) const {
    return {view_cpu_.ptr + SIZE_T(i) * view_inc_};
}
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::ViewGuest(uint32_t i) const {
    return {view_gpu_.ptr + UINT64(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::Rtv(uint32_t i) const {
    return {rtv_cpu_.ptr + SIZE_T(i) * rtv_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::CopyView(uint32_t i) const {
    return {copy_cpu_.ptr + SIZE_T(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::TextureView(uint32_t i) const {
    return {texture_cpu_.ptr + SIZE_T(i) * view_inc_};
}
D3D12_CPU_DESCRIPTOR_HANDLE D3D12Backend::Dsv(uint32_t i) const {
    return {dsv_cpu_.ptr + SIZE_T(i) * dsv_inc_};
}

void D3D12Backend::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    if (!OnRenderThread()) {
        // Prepare moved a batch's resources to their states before it
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) LOGR("D3D12: a draw batch met a resource in another state");
        return;
    }
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    L().cl->ResourceBarrier(1, &b);
    cur = want;
}

// Targets

// the title never says how tall a target is: the scissor it draws with is its height
uint32_t D3D12Backend::TargetHeight(const State& s) const {
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    return std::max<uint32_t>({Bits(br, 16, 15), s.tiled_height, 1});
}

uint64_t TargetMapKey(const Surface& sf, bool depth, uint32_t width, uint64_t key, bool scale_override = false) {
    uint64_t k = uint64_t(sf.base) | uint64_t(sf.format) << 12 | uint64_t(depth) << 16 | uint64_t(sf.samples) << 17 |
                 uint64_t(width) << 24;
    return k ^ key * 0x9E3779B97F4A7C15ull ^ (uint64_t(scale_override) << 63);
}

// a colour target's view format when the extension left the console's
DXGI_FORMAT ReadFormat(const Target& t) {
    return t.fmt == ColorFormat(t.surface.format) ? ColorReadFormat(t.surface.format) : t.fmt;
}

Target* D3D12Backend::EnsureTarget(const Surface& sf, bool depth, uint32_t width, uint32_t height, float scale_override) {
    if (width == 0) return nullptr;
    uint64_t key = 0;
    if (ext_ && !ext_->TargetKey(sf, depth, key)) return nullptr;
    uint64_t map_key = TargetMapKey(sf, depth, width, key, scale_override != 0);
    if (!OnRenderThread()) {
        auto made = targets_.find(map_key);
        bool fits = made != targets_.end() && made->second.res && made->second.height >= height;
        return fits ? &made->second : nullptr;
    }
    Target& t = targets_[map_key];
    if (t.res && t.height >= height) return &t;
    auto& pool = depth ? free_dsv_ : free_rtv_;
    if (!t.res && pool.empty() && !depth && !spare_resolved_.empty()) DropSpare(spare_resolved_.begin());
    if (!t.res && pool.empty()) {
        LOGE("D3D12: no free %s descriptor for %ux%u target", depth ? "DSV" : "RTV", width, height);
        targets_.erase(map_key);
        return nullptr;
    }
    Target old = std::move(t);
    t = {};
    t.depth = depth;
    t.surface = sf;
    t.samples = HostSamples(sf.samples);
    t.key = key;
    t.width = width;
    t.height = std::max(height, old.height);
    t.scale = scale_override ? scale_override : scale_;
    t.fmt = depth ? DXGI_FORMAT_D32_FLOAT_S8X24_UINT : ColorFormat(sf.format);
    if (ext_) ext_->MakeTarget(sf, depth, t.width, t.height, t.scale, t.fmt);
    t.w = uint32_t(std::ceil(t.width * t.scale));
    t.h = uint32_t(std::ceil(t.height * t.scale));
    DXGI_FORMAT resource = t.fmt == ColorFormat(sf.format) ? ColorResourceFormat(sf.format) : t.fmt;
    D3D12_RESOURCE_DESC d = TextureDesc(depth ? DXGI_FORMAT_R32G8X24_TYPELESS : resource, t.w, t.h);
    d.SampleDesc.Count = t.samples;
    d.Flags = depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = t.fmt;
    t.state = depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.state, &cv, IID_PPV_ARGS(&t.res)))) {
        LOGE("D3D12: target %ux%u format %u failed", t.w, t.h, sf.format);
        if (old.res) (depth ? free_dsv_ : free_rtv_).push_back(old.view);
        span_clears_.erase(&t);
        targets_.erase(map_key);
        return nullptr;
    }
    if (old.res) {
        t.view = old.view;
        t.tag = old.tag;
        Release(old.res);
        Release(old.fb);
    } else {
        t.view = pool.back();
        pool.pop_back();
    }
    if (depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dv.ViewDimension = t.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.res.Get(), &dv, Dsv(t.view));
        L().cl->ClearDepthStencilView(Dsv(t.view), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0, 0, 0, nullptr);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC rv{};
        rv.Format = t.fmt;
        rv.ViewDimension = t.samples > 1 ? D3D12_RTV_DIMENSION_TEXTURE2DMS : D3D12_RTV_DIMENSION_TEXTURE2D;
        dev_->CreateRenderTargetView(t.res.Get(), &rv, Rtv(t.view));
        float black[4] = {};
        L().cl->ClearRenderTargetView(Rtv(t.view), black, 0, nullptr);
    }
    // a grown target keeps what was drawn
    if (old.res && t.samples == 1 && old.fmt == t.fmt && old.scale == t.scale) {
        Transition(old.res.Get(), old.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION src{old.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    }
    return &t;
}

// want samples, fewer until the GPU has them for every target format; 0 is 1
uint32_t D3D12Backend::Samples(uint32_t want) {
    static constexpr DXGI_FORMAT kFormats[] = {
        DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R10G10B10A2_UNORM,
        DXGI_FORMAT_R16G16_FLOAT,   DXGI_FORMAT_R16G16B16A16_FLOAT,  DXGI_FORMAT_R32_FLOAT,
        DXGI_FORMAT_R32G32_FLOAT,   DXGI_FORMAT_D32_FLOAT_S8X24_UINT,
    };
    uint32_t n = std::clamp(want, 1u, 8u);
    auto has = [&](DXGI_FORMAT f) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{f, n};
        HRESULT hr = dev_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q));
        return SUCCEEDED(hr) && q.NumQualityLevels;
    };
    while (n > 1 && !std::all_of(std::begin(kFormats), std::end(kFormats), has)) n /= 2;
    LOGR("D3D12: MSAA %ux (asked %u)", n, want);
    return n;
}

// every target dropped, their views back in the pools
void D3D12Backend::DropTargets() {
    for (auto& [key, t] : targets_) (t.depth ? free_dsv_ : free_rtv_).push_back(t.view);
    targets_.clear();
    span_clears_.clear();
    cap_rt_ = nullptr;
    Unbind();
}

// RB_SURFACE_INFO: pitch in pixels, samples 1, 2 or 4
uint32_t SurfacePitch(const State& s) { return Bits(s.Reg(kRbSurfaceInfo), 0, 14); }
uint32_t SurfaceSamples(const State& s) { return 1u << std::min<uint32_t>(Bits(s.Reg(kRbSurfaceInfo), 16, 2), 2); }
uint32_t TargetWidth(const State& s) { return std::max(SurfacePitch(s), s.tiled_width); }

uint32_t ColorInfo(const State& s, uint32_t i) { return s.Reg(i == 0 ? kRbColorInfo : kRbColor1Info + i - 1); }

// the _AS_ formats keep the same EDRAM bytes as their base format, so they are one target with it
uint32_t EdramColorFormat(uint32_t f) {
    constexpr uint32_t k2_10_10_10_As10_10_10_10 = 10;
    constexpr uint32_t k2_10_10_10_FloatAs16_16_16_16 = 12;
    if (f == k2_10_10_10_As10_10_10_10) return 2;
    if (f == k2_10_10_10_FloatAs16_16_16_16) return 3;
    return f;
}

Target* D3D12Backend::ColorTarget(const State& s, uint32_t i, uint32_t height) {
    uint32_t info = ColorInfo(s, i);
    Surface sf{Bits(info, 0, 12), EdramColorFormat(Bits(info, 16, 4)), SurfaceSamples(s), SurfacePitch(s)};
    return EnsureTarget(sf, false, TargetWidth(s), height, i == 0 && NativeColor(s) ? 1.0f : 0.0f);
}

Target* D3D12Backend::DepthTarget(const State& s, uint32_t height) {
    uint32_t info = s.Reg(kRbDepthInfo);
    Surface sf{Bits(info, 0, 12), Bits(info, 16, 1), SurfaceSamples(s), SurfacePitch(s)};
    return EnsureTarget(sf, true, TargetWidth(s), height, ShadowScale(s));
}

// EDRAM tiles hold 80 x 16 samples of 32 bits, 40 x 16 of 64
uint32_t D3D12Backend::SpanTiles(const Target& t) const {
    const Surface& sf = t.surface;
    uint32_t tile_w = !t.depth && WideColor(sf.format) ? 40 : 80;
    uint32_t sx = sf.samples == 4 ? 2 : 1;
    uint32_t sy = sf.samples >= 2 ? 2 : 1;
    uint32_t cols = (sf.pitch * sx + tile_w - 1) / tile_w;
    uint32_t rows = (t.height * sy + kTileRows - 1) / kTileRows;
    return cols * rows;
}

void D3D12Backend::ClearTarget(Target& t, uint32_t flags, const float color[4], float z, uint8_t stencil,
                               const D3D12_RECT* rects, uint32_t count) {
    // a whole clear replaces the held span clear where it reaches, a rect clear lands on it
    if (auto held = span_clears_.find(&t); held != span_clears_.end()) {
        if (count) {
            ApplySpanClear(t);
        } else {
            uint32_t colors = flags & kClearColors ? kClearColors : 0;
            held->second.flags &= ~(t.depth ? flags & (kClearZ | kClearStencil) : colors);
            if (!held->second.flags) span_clears_.erase(held);
        }
    }
    if (t.depth) {
        D3D12_CLEAR_FLAGS f = D3D12_CLEAR_FLAGS(((flags & kClearZ) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                ((flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        if (!f) return;
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        // depth is held reversed
        L().cl->ClearDepthStencilView(Dsv(t.view), f, 1 - z, stencil, count, rects);
    } else if (flags & kClearColors) {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        L().cl->ClearRenderTargetView(Rtv(t.view), color, count, rects);
    }
}

// the console clears EDRAM: every target the cleared range holds is cleared with it
void D3D12Backend::ClearSpan(const Target& cleared, uint32_t flags, const float color[4], float z, uint8_t stencil) {
    uint32_t first = cleared.surface.base;
    uint32_t last = std::min(first + SpanTiles(cleared), kEdramTiles);
    for (auto& [key, t] : targets_) {
        uint32_t base = t.surface.base;
        if (&t == &cleared || t.depth != cleared.depth || base < first || base >= last) continue;
        // The local lighting buffer aliases the beginning of the still-live world color surface.
        if ((WorldLighting() || world_single_submission_) && !t.depth && cleared.width < t.width &&
            t.width == uint32_t(app::kGame.world_layout->upper.x2) &&
            base == Bits(app::kGame.world_layout->color, 0, 12)) continue;
        SpanClear& held = span_clears_[&t];
        held.flags |= flags;
        if (flags & kClearColors) std::copy_n(color, 4, held.color);
        if (flags & kClearZ) held.z = z;
        if (flags & kClearStencil) held.stencil = stencil;
    }
}

void D3D12Backend::ApplySpanClear(Target& t) {
    if (!OnRenderThread()) return;  // Prepare cleared a batch's targets
    auto held = span_clears_.find(&t);
    if (held == span_clears_.end()) return;
    SpanClear c = held->second;
    span_clears_.erase(held);
    ClearTarget(t, c.flags, c.color, c.z, c.stencil, nullptr, 0);
}

// Shaders and pipelines

void D3D12Backend::WarmShaderArchiveEntry(bool vertex, const uint32_t* code, size_t words) {
    if (!code || !words || words > UINT32_MAX / sizeof(uint32_t)) return;
    const uint64_t hash = Hash64(code, words * sizeof(uint32_t));
    const ShaderStage stage = vertex ? ShaderStage::Vertex : ShaderStage::Pixel;
    auto [first, last] = archive_shaders_.equal_range(hash);
    for (; first != last; ++first) {
        const auto& s = *first->second;
        if (s.stage == stage && s.code.size() == words && !std::memcmp(s.code.data(), code, words * sizeof(uint32_t))) return;
    }
    bool wanted = false;
    variant_warmup_.ForShader(hash, stage, words, [&](const ShaderOptions&) { wanted = true; });
    if (!wanted) return;
    auto s = std::make_shared<Shader>();
    s->stage = stage;
    s->hash = hash;
    s->code.assign(code, code + words);
    s->host[size_t(ShaderTarget::Dxil)] = std::make_unique<DxilShader>();
    archive_shaders_.emplace(hash, std::move(s));
}

void D3D12Backend::BuildArchiveVariants(bool parallel) {
    // One job owns all options for a shader. Join before adoption and pipeline cache loading.
    std::vector<Shader*> shaders;
    shaders.reserve(archive_shaders_.size());
    for (const auto& entry : archive_shaders_) shaders.push_back(entry.second.get());
    auto build = [&](size_t i) {
        Shader* s = shaders[i];
        try {
            variant_warmup_.ForShader(s->hash, s->stage, s->code.size(), [&](const ShaderOptions& opt) {
                FindVariant(s, opt, true);
            });
        } catch (const std::bad_alloc&) {
            LOGR("D3D12: shader warmup allocation failed, deferring to first use");
        }
    };
    if (parallel) pool_.Run(shaders.size(), build);
    else for (size_t i = 0; i < shaders.size(); ++i) build(i);
    warmed_variants_ = 0;
    std::erase_if(archive_shaders_, [&](const auto& entry) {
        const auto& variants = Host(entry.second.get()).variants;
        warmed_variants_ += variants.size();
        return variants.empty();
    });
}

// a shader drawn again after a renderer swap keeps the variants built before it
void D3D12Backend::Adopt(Shader& s, const std::string&) {
    auto& host = s.host[size_t(ShaderTarget::Dxil)];
    if (!host) host = std::make_unique<DxilShader>();
    // On XDK 4802 this may run at the first draw. Only attach ready data.
    auto [first, last] = archive_shaders_.equal_range(s.hash);
    for (; first != last; ++first) {
        const auto& entry = first->second;
        if (s.stage == entry->stage && s.code == entry->code) {
            Host(&s).prepared = entry;
            break;
        }
    }
}

// Slow jobs overlap across workers. Keep their wall-clock ranges separate from the summed frame counters.
struct HitchJobTimer {
    uint64_t epoch = hitch::enabled ? hitch::context.load(std::memory_order_relaxed) : 0;
    uint64_t start = (epoch & 1) ? hitch::Now() : 0;

    uint64_t SlowNs() const {
        if (!start) return 0;
        const auto ns = hitch::Now() - start;
        return ns >= 2'000'000 && hitch::context.load(std::memory_order_relaxed) == epoch ? ns : 0;
    }
    void Report(const char* name, uint64_t key, uint64_t ns) const {
        if (ns) LOGR("Hitch job=%s tid=%lu key=%016llx start_ns=%llu ms=%.3f", name, GetCurrentThreadId(),
                     (unsigned long long)key, (unsigned long long)start, hitch::Ms(ns));
    }
};

Variant* D3D12Backend::EnsureVariant(Shader* s, const ShaderOptions& opt) {
    Lane& lane = L();
    Lane::LastVariant& last = lane.variants[s->stage == ShaderStage::Vertex ? 0 : 1];
    if (last.shader != s || std::memcmp(&last.opt, &opt, sizeof(opt)) != 0) {
        uint64_t key = Hash64(&opt, sizeof(opt), s->hash);
        auto kept = lane.kept_variants.find(key);
        bool same = kept != lane.kept_variants.end() &&
                    (kept->second->source == s || kept->second->source == Host(s).prepared.get()) &&
                    std::memcmp(&kept->second->opt, &opt, sizeof(opt)) == 0;
        last.variant = same ? kept->second : nullptr;
        if (!last.variant) {
            const HitchJobTimer wait;
            uint64_t waited;
            {
                std::lock_guard lock(shared_lock_);
                waited = wait.SlowNs();
                last.variant = FindVariant(s, opt);
                lane.kept_variants[key] = last.variant;
            }
            wait.Report("variant_lock", key, waited);
        }
        last.shader = s;
        last.opt = opt;
    }
    if (last.variant->building.load(std::memory_order_acquire)) {
        return nullptr;
    }
    return last.variant->dxil.empty() ? nullptr : last.variant;
}

// Per-launch collection only. Log identities and timings, never shader contents.
bool ShaderTrace() {
    static const bool enabled = [] {
        const char* flag = std::getenv("XEX_SHADER_TRACE");
        return diag::Enabled() && flag && !std::strcmp(flag, "1");
    }();
    return enabled;
}

void TraceVariant(const Variant& v, uint64_t recipe, const char* path, uint64_t start) {
    if (!v.source) return;
    LOGR("ShaderTrace shader path=%s guest=%016llx recipe=%016llx dxil=%016llx ms=%.3f", path,
         (unsigned long long)v.source->hash, (unsigned long long)recipe,
         (unsigned long long)(v.dxil.empty() ? 0 : v.key), hitch::Ms(hitch::Now() - start));
}

// on a build thread when async
void BuildVariant(Variant& v, const std::string& hlsl, const wchar_t* profile, uint64_t recipe) {
    const HitchJobTimer build;
    const uint64_t start = ShaderTrace() ? hitch::Now() : 0;
    if (!CompileHlsl(hlsl, profile, v.dxil)) v.dxil.clear();
    v.key = Hash64(v.dxil.data(), v.dxil.size());
    if (start) TraceVariant(v, recipe, v.building.load() ? "async" : "sync", start);
    v.building.store(false, std::memory_order_release);
    build.Report("shader_build", recipe, build.SlowNs());
}

// Keep ordinary variants intact for shared world shaders and while HD compilation is pending.
Variant* D3D12Backend::UiVariant(const Variant& source) {
    std::lock_guard lock(shared_lock_);
    auto [it, added] = ui_variants_.try_emplace(source.key);
    if (added) {
        auto entry = std::make_shared<Variant>();
        it->second = entry;
        const auto& shader = *source.source;
        auto hlsl = TranslateShader(shader.stage, shader.code.data(), shader.code.size(), source.opt, entry->info);
        if (!app::kGame.ui_shader(source.key, hlsl)) return nullptr;
        if (FindHlsl(hlsl, L"ps_6_0", entry->dxil)) {
            entry->key = Hash64(entry->dxil.data(), entry->dxil.size());
        } else {
            entry->building = true;
            Post([entry, hlsl = std::move(hlsl), key = source.key] { BuildVariant(*entry, hlsl, L"ps_6_0", key); });
        }
        LOGR("D3D12: HD UI shader requested for %016llx", static_cast<unsigned long long>(source.key));
    }
    auto* v = it->second.get();
    return v->building.load(std::memory_order_acquire) || v->dxil.empty() ? nullptr : v;
}

Variant* D3D12Backend::FindVariant(Shader* s, const ShaderOptions& opt, bool warm) {
    uint64_t key = Hash64(&opt, sizeof(opt), s->hash);
    auto& variants = Host(s).variants;
    auto [begin, end] = variants.equal_range(key);
    for (auto it = begin; it != end; ++it)
        if (!std::memcmp(&it->second->opt, &opt, sizeof(opt))) return it->second.get();
    if (const auto& prepared = Host(s).prepared) {
        const auto& ready = Host(prepared.get()).variants;
        auto [first, last] = ready.equal_range(key);
        for (; first != last; ++first) {
            if (!std::memcmp(&first->second->opt, &opt, sizeof(opt))) {
                used_warm_variants_.fetch_add(1, std::memory_order_relaxed);
                return first->second.get();
            }
        }
    }
    auto v = std::make_unique<Variant>();
    v->source = s;
    v->opt = opt;
    const HitchJobTimer translation;
    std::string hlsl = TranslateShader(s->stage, s->code.data(), s->code.size(), opt, v->info);
    translation.Report("shader_translate", key, translation.SlowNs());
    const wchar_t* profile = s->stage == ShaderStage::Vertex ? L"vs_6_0" : L"ps_6_0";
    if (!warm) {
        ++g_perf.shaders;
        variant_warmup_.Observe(s->hash, s->stage, s->code.size(), opt);
    }
    const uint64_t start = ShaderTrace() ? hitch::Now() : 0;
    if (FindHlsl(hlsl, profile, v->dxil)) {
        v->key = Hash64(v->dxil.data(), v->dxil.size());
        if (start) TraceVariant(*v, key, "hit", start);
    } else if (!warm && Async()) {
        v->building = true;
        auto* pending = variants.emplace(key, std::move(v))->second.get();
        Post([pending, hlsl = std::move(hlsl), profile, key] { BuildVariant(*pending, hlsl, profile, key); });
        return pending;
    } else {
        BuildVariant(*v, hlsl, profile, key);
    }
    if (warm && v->dxil.empty()) return nullptr; // normal first use may retry a failed speculative compile
    if (warm && combined_renderer_ && s->stage == ShaderStage::Vertex && !g_shader_hooks &&
        app::kGame.packed_vertex_key && app::kGame.packed_vertex_key(v->key) && SpecializePackedFetch(hlsl)) {
        std::vector<uint8_t> code;
        if ((FindHlsl(hlsl, profile, code) || CompileHlsl(hlsl, profile, code)) && !code.empty()) {
            const uint64_t original = v->key;
            v->dxil = std::move(code);
            v->key = Hash64(v->dxil.data(), v->dxil.size());
            std::lock_guard lock(shared_lock_);
            packed_variants_.try_emplace(original, PackedVariant{v->key, v->dxil});
        }
    }
    return variants.emplace(key, std::move(v))->second.get();
}

void FillBlend(const PipelineKey& k, D3D12_BLEND_DESC& d) {
    d.AlphaToCoverageEnable = Bits(k.color_control, 4, 1);
    d.IndependentBlendEnable = TRUE;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t b = k.blend[i];
        D3D12_RENDER_TARGET_BLEND_DESC& rt = d.RenderTarget[i];
        rt.SrcBlend = BlendFactor(Bits(b, 0, 5), false);
        rt.BlendOp = BlendOp(Bits(b, 5, 3));
        rt.DestBlend = BlendFactor(Bits(b, 8, 5), false);
        rt.SrcBlendAlpha = BlendFactor(Bits(b, 16, 5), true);
        rt.BlendOpAlpha = BlendOp(Bits(b, 21, 3));
        rt.DestBlendAlpha = BlendFactor(Bits(b, 24, 5), true);
        // one, zero, add on both is no blending
        rt.BlendEnable = (b & 0x1FFF1FFF) != 0x00010001;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = UINT8(Bits(k.color_mask, 4 * i, 4));
    }
}

// RB_DEPTHCONTROL: stencil 0, z 1, z write 2, z func 4, back stencil 7, stencil func, fail, pass, z fail from 8,
// the back face's from 20
void FillDepthStencil(const PipelineKey& k, D3D12_DEPTH_STENCIL_DESC& d) {
    uint32_t c = k.depth_control;
    d.DepthEnable = Bits(c, 1, 1);
    d.DepthWriteMask = Bits(c, 2, 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    d.DepthFunc = ReversedCompare(Bits(c, 4, 3));
    d.StencilEnable = Bits(c, 0, 1);
    d.StencilReadMask = UINT8(Bits(k.stencil, 0, 8));
    d.StencilWriteMask = UINT8(Bits(k.stencil, 8, 8));
    auto face = [&](uint32_t at, D3D12_DEPTH_STENCILOP_DESC& f) {
        f.StencilFunc = Compare(Bits(c, at, 3));
        f.StencilFailOp = D3D12_STENCIL_OP(Bits(c, at + 3, 3) + 1);
        f.StencilPassOp = D3D12_STENCIL_OP(Bits(c, at + 6, 3) + 1);
        f.StencilDepthFailOp = D3D12_STENCIL_OP(Bits(c, at + 9, 3) + 1);
    };
    face(8, d.FrontFace);
    face(Bits(c, 7, 1) ? 20 : 8, d.BackFace);
}

// PA_SU_SC_MODE_CNTL: cull front 0, back 1, clockwise front 2, polygon mode 3, front type 5, offsets 11 and 12,
// multisample 15
void FillRasterizer(const PipelineKey& k, D3D12_RASTERIZER_DESC& d) {
    uint32_t m = k.su_mode;
    d.FillMode = Bits(m, 3, 2) && Bits(m, 5, 3) == 1 ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    d.CullMode = Bits(m, 0, 1) ? D3D12_CULL_MODE_FRONT : (Bits(m, 1, 1) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
    d.FrontCounterClockwise = !Bits(m, 2, 1);
    if (Bits(m, 11, 2)) {
        // the console's offset is in 24 bit depth units; negated for reversed depth
        d.DepthBias = -int32_t(k.poly_offset[1] * 16777216.0f);
        d.SlopeScaledDepthBias = -k.poly_offset[0];
    }
    d.DepthClipEnable = TRUE;
    d.MultisampleEnable = Bits(m, 15, 1);
}

void D3D12Backend::FillPipelineDesc(const PipelineKey& k, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const {
    d.pRootSignature = root_.Get();
    FillBlend(k, d.BlendState);
    d.SampleMask = UINT_MAX;
    FillRasterizer(k, d.RasterizerState);
    FillDepthStencil(k, d.DepthStencilState);
    d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE(k.strip_cut);
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE(k.topology);
    for (uint32_t i = 0; i < 4; i++) {
        d.RTVFormats[i] = DXGI_FORMAT(k.rt_formats[i]);
        if (k.rt_formats[i]) d.NumRenderTargets = i + 1;
    }
    d.DSVFormat = DXGI_FORMAT(k.ds_format);
    d.SampleDesc.Count = k.samples;
}

ID3D12PipelineState* D3D12Backend::EnsurePipeline(const PipelineKey& k, const Variant& vs, const Variant* ps) {
    Lane& lane = L();
    if (lane.last_pso && std::memcmp(&k, &lane.last_key, sizeof(k)) == 0) return lane.last_pso;
    lane.last_key = k;
    uint64_t key = Hash64(&k, sizeof(k));
    auto kept = lane.pipelines.find(key);
    if (kept != lane.pipelines.end()) {
        lane.last_pso = kept->second;
        return lane.last_pso;
    }
    const HitchJobTimer wait;
    uint64_t waited;
    {
        std::lock_guard lock(shared_lock_);
        waited = wait.SlowNs();
        lane.last_pso = FindPipeline(k, vs, ps);
        // A pipeline still building comes back null, so it is looked for again.
        if (lane.last_pso) lane.pipelines.emplace(key, lane.last_pso);
    }
    wait.Report("pipeline_lock", key, waited);
    return lane.last_pso;
}

ID3D12PipelineState* D3D12Backend::FindPipeline(const PipelineKey& k, const Variant& vs, const Variant* ps) {
    if (built_ready_.load(std::memory_order_acquire)) TakeBuilt();
    uint64_t key = Hash64(&k, sizeof(k));
    auto it = pipelines_.find(key);
    if (it != pipelines_.end()) return it->second.Get();
    BuiltPipeline b{k, {vs.dxil.data(), vs.dxil.size()}};
    if (ps) b.ps = {ps->dxil.data(), ps->dxil.size()};
    if (Async()) {
        if (!building_.insert(key).second) return nullptr;
        g_perf.pipelines++;
        Post([this, b]() mutable {
            b.pso = MakePipeline(b, true);
            std::lock_guard lock(built_lock_);
            built_.push_back(std::move(b));
            built_ready_.store(true, std::memory_order_release);
        });
        return nullptr;
    }
    g_perf.pipelines++;
    b.pso = MakePipeline(b, false);
    if (b.pso) CachePipeline(b);
    pipelines_[key] = b.pso;
    return b.pso.Get();
}

// any thread
ComPtr<ID3D12PipelineState> D3D12Backend::MakePipeline(const BuiltPipeline& b, bool async) const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    FillPipelineDesc(b.key, d);
    d.VS = b.vs;
    d.PS = b.ps;
    ComPtr<ID3D12PipelineState> pso;
    const HitchJobTimer create;
    const uint64_t start = ShaderTrace() ? hitch::Now() : 0;
    const HRESULT result = dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    if (start) LOGR("ShaderTrace pipeline path=%s key=%016llx vs=%016llx ps=%016llx samples=%u ms=%.3f hr=%08x",
                    async ? "async" : "sync", (unsigned long long)Hash64(&b.key, sizeof(b.key)),
                    (unsigned long long)b.key.vs, (unsigned long long)b.key.ps, b.key.samples,
                    hitch::Ms(hitch::Now() - start), unsigned(result));
    if (const uint64_t ns = create.SlowNs()) create.Report("pipeline_create", Hash64(&b.key, sizeof(b.key)), ns);
    if (FAILED(result)) {
        LOGE("D3D12: pipeline %016llx failed", static_cast<unsigned long long>(Hash64(&b.key, sizeof(b.key))));
    }
    return pso;
}

void D3D12Backend::CachePipeline(const BuiltPipeline& b) {
    if (!pipeline_writer_ || !pipeline_writer_->TryQueue(b)) WritePipeline(b);
}

void D3D12Backend::WritePipeline(const BuiltPipeline& b) {
    const HitchJobTimer save;
    {
        // A synchronous fallback may overlap a queued write. Startup rewrites finish before the worker starts.
        std::lock_guard lock(pipeline_write_lock_);
        StorePipeline(b.key, b.vs, b.ps, b.pso.Get());
    }
    if (const auto ns = save.SlowNs()) save.Report("pipeline_store", Hash64(&b.key, sizeof(b.key)), ns);
}

// Install completed pipelines once. The cache worker never takes either publication lock.
void D3D12Backend::TakeBuilt() {
    const HitchJobTimer publish;
    std::lock_guard lock(built_lock_);
    built_ready_ = false;
    for (BuiltPipeline& b : built_) {
        uint64_t key = Hash64(&b.key, sizeof(b.key));
        building_.erase(key);
        // A synchronous query draw may have built this key while its earlier async job was still running.
        // Lane caches hold raw PSO pointers, so a successful installed pipeline must keep its lifetime.
        auto existing = pipelines_.find(key);
        if (existing != pipelines_.end() && existing->second) continue;
        if (b.pso) CachePipeline(b);
        pipelines_[key] = std::move(b.pso);
    }
    const size_t count = built_.size();
    built_.clear();
    if (const uint64_t ns = publish.SlowNs()) {
        LOGR("Hitch job=pipeline_publish tid=%lu count=%zu start_ns=%llu ms=%.3f", GetCurrentThreadId(), count,
             (unsigned long long)publish.start, hitch::Ms(ns));
    }
}

void D3D12Backend::WarmResolvePipelines() {
    const auto start = std::chrono::steady_clock::now();
    unsigned attempted = 0, ready = 0;
    auto warm = [&](DXGI_FORMAT format, bool ms, bool display) {
        ++attempted;
        if (EnsureResolvePipeline(format, ms, display, display)) ++ready;
    };
    try {
        warm(kSwapFormat, false, true);
        if (pair_world_resolves_) {
            for (bool ms : {false, true}) {
                ++attempted;
                if (EnsureResolvePipeline(DXGI_FORMAT_R8G8B8A8_UNORM, ms, false, false, true)) ++ready;
                else pair_world_resolves_ = false;
            }
        }
        for (const auto& [format, multisampled] : app::kGame.prewarm_resolve_formats) {
            const auto& fi = xenos::Info(xenos::TexFormat(format));
            if (fi.block != 1 || fi.convert == xenos::Convert::Unsupported) continue;
            warm(fi.host, false, false);
            if (multisampled && msaa_ > 1) warm(fi.host, true, false);
        }
    } catch (const std::bad_alloc&) {
        LOGR("D3D12: stopped resolve pipeline warmup under memory pressure");
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start);
    LOGR("D3D12: %u/%u display and resolve pipelines ready at startup in %lld ms", ready, attempted,
         static_cast<long long>(elapsed.count()));
}

std::string ResolveSource(bool ms, bool filter, bool display_gamma, bool dual) {
    return std::string("#define DISPLAY_GAMMA ") + (display_gamma ? "1" : "0") +
           "\n#define MS " + (ms ? "1" : "0") + "\n#define FILTER " + (filter ? "1" : "0") + "\n" +
           (dual ? "#define DUAL_RESOLVE 1\n" : "") + kResolveHlsl;
}

ID3D12PipelineState* D3D12Backend::EnsureResolvePipeline(DXGI_FORMAT rtv, bool ms, bool filter, bool display_gamma, bool dual) {
    uint64_t key = uint64_t(rtv) << 3 | uint64_t(display_gamma) << 2 | uint64_t(filter) << 1 | ms;
    if (dual) key |= 1ull << 32;
    auto cached = resolve_pipelines_.find(key);
    if (cached != resolve_pipelines_.end()) return cached->second.Get();
    std::string src = ResolveSource(ms, filter, display_gamma, dual);
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    if (!CompileHlsl("#define vs main\n" + src, L"vs_6_0", vs)) return nullptr;
    if (!CompileHlsl("#define ps main\n" + src, L"ps_6_0", ps)) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    if (dual) {
        d.NumRenderTargets = 2;
        d.RTVFormats[1] = DXGI_FORMAT_R32_FLOAT;
    }
    d.SampleDesc.Count = 1;
    ComPtr<ID3D12PipelineState> pso;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return resolve_pipelines_.emplace(key, std::move(pso)).first->second.Get();
}

// Textures

// change detection over large spans: four lanes run side by side instead of one multiply chain
uint64_t SpanHash(const void* data, size_t n, uint64_t seed) {
    constexpr uint64_t kMul = 0x9E3779B97F4A7C15ull;
    constexpr size_t kLanes = 4;
    auto* p = static_cast<const uint8_t*>(data);
    uint64_t h[kLanes] = {seed, seed + 1, seed + 2, seed + 3};
    size_t i = 0;
    for (; i + kLanes * 8 <= n; i += kLanes * 8) {
        for (size_t k = 0; k < kLanes; k++) {
            uint64_t v;
            std::memcpy(&v, p + i + k * 8, 8);
            h[k] = (h[k] ^ v) * kMul;
            h[k] ^= h[k] >> 29;
        }
    }
    return Hash64(h, sizeof(h), Hash64(p + i, n - i, n));
}

// the guest bytes a texture covers, levels and faces included, as address and size
template <class F>
void EachSpan(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels, F f) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    for (const xenos::Level& l : levels) {
        uint64_t bytes = uint64_t(l.pitch_blocks) * l.rows_blocks * fi.bytes;
        uint64_t total = l.face_stride ? uint64_t(l.face_stride) * (t.depth - 1) + bytes : bytes;
        f(l.address, uint32_t(std::min<uint64_t>(total, UINT32_MAX - l.address)));
    }
}

uint64_t GuestHash(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels) {
    uint64_t h = 0;
    EachSpan(t, levels, [&](uint32_t address, uint32_t size) {
        const auto* data = xenos::TextureBytes(Guest(0), address, size);
        if (data) h = SpanHash(data, size, h);
    });
    return h;
}

// checks a texture's bytes hold before its pages are watched for writes: well past a 15 fps video even at 2000 fps
constexpr uint32_t kWatchAfter = 240;

uint32_t PhysicalOf(uint32_t address) { return address & (mem::kPhysicalSize - 1); }

uint64_t PageWrites(const Texture& tex) {
    uint64_t sum = 0;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        sum += mem::WriteSum(PhysicalOf(address), size);
    });
    return sum;
}

// Validate the same ranges GuestHash reads, including faces and mip levels.
// A live slot alone cannot prove that its contents survived a replacement.
bool VirtualTextureHeld(const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels,
                        uint64_t epoch, uint32_t& pages) {
    if (!epoch || levels.empty() || !xenos::VirtualAddress(t.base) ||
        (t.mip_base && !xenos::VirtualAddress(t.mip_base))) return false;
    const auto read = xenos::texture_source.load(std::memory_order_acquire);
    if (!read) return false;
    bool held = true;
    EachSpan(t, levels, [&](uint32_t address, uint32_t size) {
        if (!held && !pages) return;
        if (!size || !xenos::VirtualAddress(address) || size > mem::kLargeEnd - address ||
            read(address, size) != mem::Base() + address ||
            !mem::SnapshotSpanUnchanged(mem::Base() + address, size, epoch, pages)) held = false;
    });
    return held;
}

// nothing wrote a watched texture's pages since it was watched; a write ends the watch
bool Unwritten(Texture& tex, const gpu::MappedCaptures& pool) {
    if (tex.virtual_epoch) {
        uint32_t no_arm = 0;
        if (pool.map_city_streams && !pool.ShadowFailed() &&
            VirtualTextureHeld(tex.guest, tex.guest_levels, tex.virtual_epoch, no_arm)) return true;
        tex.virtual_epoch = 0;
        return false;
    }
    if (!tex.watched) return false;
    uint64_t writes = mem::Writes();
    if (writes == tex.writes_seen) return true;
    if (PageWrites(tex) != tex.write_sum) {
        tex.watched = false;
        tex.stable = 0;
        return false;
    }
    tex.writes_seen = writes;
    return true;
}

// counts before protection: a write that lands after the hash that follows still moves them
bool WatchPages(Texture& tex) {
    if (xenos::VirtualTexture(tex.guest)) return false;
    tex.writes_seen = mem::Writes();
    tex.write_sum = PageWrites(tex);
    bool ok = true;
    EachSpan(tex.guest, tex.guest_levels, [&](uint32_t address, uint32_t size) {
        ok = ok && mem::Watch(PhysicalOf(address), size);
    });
    tex.watched = ok;
    return ok;
}

DXGI_FORMAT HostTextureFormat(const xenos::TextureFetch& t) {
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    bool is_signed = std::any_of(std::begin(t.sign), std::end(t.sign), [](xenos::Sign s) {
        return s == xenos::Sign::Signed;
    });
    return is_signed && fi.host_signed != DXGI_FORMAT_UNKNOWN ? fi.host_signed : fi.host;
}

// a committed resource per texture cost ~0.25 ms on the render thread, hundreds a frame while the title streams
constexpr uint64_t kTextureHeapSize = 128ull << 20;

ComPtr<ID3D12Resource> D3D12Backend::PlaceTexture(const D3D12_RESOURCE_DESC& d, D3D12_RESOURCE_STATES state) {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_ALLOCATION_INFO info = dev_->GetResourceAllocationInfo(0, 1, &d);
    if (info.SizeInBytes > kTextureHeapSize) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&res));
        return res;
    }
    uint64_t at = (texture_heap_used_ + info.Alignment - 1) & ~(info.Alignment - 1);
    if (texture_heaps_.empty() || at + info.SizeInBytes > kTextureHeapSize) {
        D3D12_HEAP_DESC hd{kTextureHeapSize, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES};
        ComPtr<ID3D12Heap> heap;
        if (FAILED(dev_->CreateHeap(&hd, IID_PPV_ARGS(&heap)))) return res;
        texture_heaps_.push_back(heap);
        at = 0;
    }
    if (FAILED(dev_->CreatePlacedResource(texture_heaps_.back().Get(), at, &d, state, nullptr, IID_PPV_ARGS(&res)))) {
        return res;
    }
    texture_heap_used_ = at + info.SizeInBytes;
    return res;
}

Texture* D3D12Backend::EnsureTexture(const xenos::TextureFetch& t) {
    if (!t.base || xenos::Info(t.format).convert == xenos::Convert::Unsupported) return nullptr;
    std::vector<xenos::Level> levels = xenos::Levels(t);
    if (levels.empty()) return nullptr;
    uint64_t key = Hash64(&levels[0], levels.size() * sizeof(xenos::Level),
                          uint64_t(t.format) | uint64_t(t.dimension) << 8 | uint64_t(t.depth) << 16 |
                              uint64_t(HostTextureFormat(t)) << 32);
    Texture& tex = textures_[key];
    if (!tex.res) {
        bool volume = t.dimension == xenos::Dimension::D3;
        tex.format = HostTextureFormat(t);
        tex.levels = uint32_t(levels.size());
        // block compressed textures are whole blocks on the host
        uint32_t block = xenos::Info(t.format).host_block;
        uint32_t w = (t.width + block - 1) / block * block;
        uint32_t h = (t.height + block - 1) / block * block;
        D3D12_RESOURCE_DESC d = TextureDesc(tex.format, w, h, t.depth, tex.levels, volume);
        tex.state = D3D12_RESOURCE_STATE_COPY_DEST;
        tex.res = PlaceTexture(d, tex.state);
        if (!tex.res) {
            textures_.erase(key);
            return nullptr;
        }
        tex.checked = ~0ull;
        tex.guest = t;
        tex.guest_levels = levels;
    }
    if (tex.checked != presents_) {
        tex.checked = presents_;
        if (!Unwritten(tex, city_pool_)) CheckBytes(tex, t, levels);
    }
    if (tex.pack_gen != texturedumper::Generation() || tex.hd_ui != hd_ui_ ||
        (tex.pack_variant && tex.pack_variant != texturedumper::VariantGeneration())) LatchPackKey(tex, t);
    if (auto job = UiArt::Take(tex.ui_job); job && !job->result.levels.empty()) {
        auto [it, created] = ui_art_.try_emplace(job->key);
        if (created) {
            CreatePackTexture(it->second, job->result);
            if (it->second.res) LOGR("D3D12: HD UI texture %ux%u -> %ux%u (format %u, %zu levels)",
                t.width, t.height, job->result.width, job->result.height, unsigned(t.format), job->result.levels.size());
        }
        if (it->second.res) tex.swap = &it->second;
    }
    if (tex.pack_key) LatchPackImage(tex);
    return &tex;
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void D3D12Backend::LatchPackKey(Texture& tex, const xenos::TextureFetch& t) {
    tex.pack_gen = texturedumper::Generation();
    tex.pack_variant = 0;
    tex.hd_ui = hd_ui_;
    tex.ui_job.reset();
    tex.swap = nullptr;
    tex.pack_key = 0;
    const bool ui = hd_ui_ && app::kGame.ui_candidate && app::kGame.ui_texture &&
        t.dimension == xenos::Dimension::D2 && t.depth == 1 && app::kGame.ui_candidate(t);
    if (!ui && !texturedumper::Covers(t, tex.format)) return;
    std::vector<xenos::Level> levels = xenos::Levels(t);
    texturedumper::Image img{tex.format, t.width, t.height, std::vector<texturedumper::Level>(1)};
    xenos::LoadLevel(Guest(0), t, levels[0], 0, img.levels[0].px, img.levels[0].pitch);
    uint64_t key = texturedumper::Key(t, img.levels[0]);
    const bool dump = texturedumper::WantsDump(key);
    tex.pack_key = texturedumper::ReplacementKey(key, img.levels[0], tex.pack_variant);
    if (!tex.pack_key && ui) {
        if (auto it = ui_art_.find(key); it != ui_art_.end()) {
            if (it->second.res) tex.swap = &it->second;
        } else {
            // Preserve the native image until its HD version is ready. Keep the
            // original level for an optional dump, never the reconstructed one.
            UiArt::Queue(tex.ui_job, key, dump ? img : std::move(img), app::kGame.ui_texture,
                         [](auto job) { Post(std::move(job)); });
        }
    }
    if (dump) {
        img.levels.resize(levels.size());
        for (size_t l = 1; l < levels.size(); l++) {
            xenos::LoadLevel(Guest(0), t, levels[l], 0, img.levels[l].px, img.levels[l].pitch);
        }
        texturedumper::Dump(key, std::move(img));
    }
}

// the pack image for the texture's bytes once it has loaded; textures with the same bytes share its GPU copy
void D3D12Backend::LatchPackImage(Texture& tex) {
    auto it = pack_textures_.find(tex.pack_key);
    if (it == pack_textures_.end()) {
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(tex.pack_key, img);
        if (got == texturedumper::Lookup::Loading) return;
        if (got == texturedumper::Lookup::None) {
            tex.pack_key = 0;
            return;
        }
        it = pack_textures_.try_emplace(tex.pack_key).first;
        CreatePackTexture(it->second, img);
    }
    if (it->second.res) tex.swap = &it->second;
    tex.pack_key = 0;
}

void D3D12Backend::CreatePackTexture(Texture& r, const texturedumper::Image& img) {
    r.format = img.format;
    r.levels = uint32_t(img.levels.size());
    D3D12_RESOURCE_DESC d = TextureDesc(r.format, img.width, img.height, 1, r.levels);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    r.state = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, r.state, nullptr, IID_PPV_ARGS(&r.res)))) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    for (uint32_t l = 0; l < r.levels; l++) UploadRows(r.res.Get(), l, img.levels[l].px, img.levels[l].pitch);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets go
// of its old copy before it draws
void D3D12Backend::ReleasePackTextures() {
    for (auto& [key, pack] : pack_textures_) CurrentFrame().garbage.push_back(pack.res);
    pack_textures_.clear();
    texture_views_.clear();
    texture_view_resets_++;
}

// the bytes hashed again and uploaded when they changed; bytes that held long enough get their pages watched first, so
// the hash after it sees every write before it
void D3D12Backend::CheckBytes(Texture& tex, const xenos::TextureFetch& t, const std::vector<xenos::Level>& levels) {
    bool watching = false;
    const bool virtual_texture = xenos::VirtualTexture(t);
    if (virtual_texture) {
        tex.virtual_epoch = 0;
        if (city_pool_.map_city_streams && !city_pool_.ShadowFailed()) {
            // Newly armed pages cannot validate an older hash. Recheck without
            // arming, then take a fresh hash with the certified epoch.
            const auto before = virtual_texture_pages_;
            auto epoch = mem::SnapshotEpoch();
            bool held = VirtualTextureHeld(t, levels, epoch, virtual_texture_pages_);
            if (!held && before != virtual_texture_pages_) {
                uint32_t no_arm = 0;
                epoch = mem::SnapshotEpoch();
                held = VirtualTextureHeld(t, levels, epoch, no_arm);
            }
            if (held) tex.virtual_epoch = epoch;
        }
    } else if (tex.stable >= kWatchAfter) {
        watching = WatchPages(tex);
        if (!watching) tex.stable = 0;
    }
    uint64_t h = !virtual_texture && !watching && tex.hashed_for == presents_ ? NextHash(tex) : GuestHash(t, levels);
    if (h == tex.hash) {
        tex.stable++;
        return;
    }
    tex.hash = h;
    tex.stable = 0;
    UploadTexture(tex, t);
    tex.pack_gen = 0;
}

// a texture's hash ahead, unless another thread took it
void TakeHash(Texture& tex) {
    uint32_t waiting = kHashWaiting;
    if (!tex.next_state.compare_exchange_strong(waiting, kHashTaken)) return;
    tex.next_hash = GuestHash(tex.guest, tex.guest_levels);
    tex.next_state.store(kHashDone, std::memory_order_release);
}

// the hash ahead of a texture the render thread wants now: hashed here, or waited for if a pool thread is on it
uint64_t D3D12Backend::NextHash(Texture& tex) {
    TakeHash(tex);
    while (tex.next_state.load(std::memory_order_acquire) != kHashDone) std::this_thread::yield();
    return tex.next_hash;
}

// the textures this frame bound are hashed for the next on the pool threads while the render thread goes on, as
// most are bound again
void D3D12Backend::HashAhead() {
    pool_.Wait();
    // No worker can still be gathering CPU descriptors from the old heap here.
    if (combined_renderer_ && texture_views_.size() >= kTextureViews) {
        texture_views_.clear();
        ++texture_view_resets_;
    }
    hash_ahead_.clear();
    for (auto& [fetch, tex] : frame_textures_) {
        if (!tex || tex->hashed_for == presents_ || xenos::VirtualTexture(tex->guest) || Unwritten(*tex, city_pool_)) continue;
        if (app::kGame.defer_texture_hash && app::kGame.defer_texture_hash(tex->guest)) continue;
        tex->hashed_for = presents_;
        tex->next_state.store(kHashWaiting, std::memory_order_relaxed);
        hash_ahead_.push_back(tex);
    }
    pool_.Start(hash_ahead_.size(), hash_job_);
}

// EnsureTexture once per fetch constant and frame
Texture* D3D12Backend::FrameTexture(const uint32_t fetch[6], const xenos::TextureFetch& t) {
    auto upload = t;
    if (t.stacked_layers > 1) {
        upload.depth = t.stacked_layers;
        const auto levels = xenos::Levels(upload);
        if (levels.empty()) return nullptr;
        // A partially resolved array must not fall back to stale RAM. Retry after its remaining layers arrive.
        for (uint32_t i = 0; i < t.stacked_layers; ++i) {
            uint64_t base = uint64_t(t.base) + uint64_t(i) * levels[0].face_stride;
            if (base > UINT32_MAX) return nullptr;
            for (const auto& [key, r] : resolved_) if (uint32_t(key) == base) return nullptr;
        }
    }
    std::array<uint32_t, 6> key;
    std::copy(fetch, fetch + 6, key.begin());
    if (!OnRenderThread()) {
        auto made = frame_textures_.find(key);
        return made != frame_textures_.end() ? made->second : nullptr;
    }
    auto [it, added] = frame_textures_.try_emplace(key, nullptr);
    if (added) it->second = EnsureTexture(upload);
    return it->second;
}

// a level's slice into plane z of an upload footprint
void CopyRows(const std::vector<uint8_t>& rows, uint32_t pitch, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp,
              UINT row_count, UINT64 row_size, uint32_t z, uint8_t* out) {
    for (UINT r = 0; r < row_count; r++) {
        size_t src = size_t(r) * pitch;
        if (src + row_size > rows.size()) break;
        std::memcpy(out + (size_t(z) * row_count + r) * fp.Footprint.RowPitch, rows.data() + src, size_t(row_size));
    }
}

// each level of each face or array slice is a subresource; a volume's slices are planes of one
void D3D12Backend::UploadTexture(Texture& tex, const xenos::TextureFetch& t) {
    std::vector<xenos::Level> levels = xenos::Levels(t);
    bool volume = t.dimension == xenos::Dimension::D3;
    uint32_t faces = volume ? 1 : t.depth;
    Transition(tex.res.Get(), tex.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RESOURCE_DESC desc = tex.res->GetDesc();
    std::vector<uint8_t> rows;
    tex.flags = 0;
    g_perf.tex_uploads++;
    for (uint32_t face = 0; face < faces; face++) {
        for (uint32_t l = 0; l < levels.size(); l++) {
            uint32_t sub = l + face * tex.levels;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
            UINT row_count;
            UINT64 row_size;
            UINT64 total;
            dev_->GetCopyableFootprints(&desc, sub, 1, 0, &fp, &row_count, &row_size, &total);
            Alloc a = UploadTexels(total);
            g_perf.tex_bytes += total;
            uint32_t planes = volume ? fp.Footprint.Depth : 1;
            const uint8_t* memory = Guest(0);
            for (uint32_t z = 0; z < planes; z++) {
                uint32_t pitch = 0;
                xenos::LoadLevel(memory, t, levels[l], volume ? z : face, rows, pitch);
                if (ext_) ext_->Decoded(t, volume ? z : face, l, rows, pitch, tex.flags);
                CopyRows(rows, pitch, fp, row_count, row_size, z, a.cpu);
            }
            fp.Offset = a.offset;
            D3D12_TEXTURE_COPY_LOCATION dst{tex.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
            dst.SubresourceIndex = sub;
            D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
            src.PlacedFootprint = fp;
            L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
    }
}

// one 2D subresource from host rows
void D3D12Backend::UploadRows(ID3D12Resource* res, uint32_t sub, const std::vector<uint8_t>& rows, uint32_t pitch) {
    D3D12_RESOURCE_DESC desc = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT row_count;
    UINT64 row_size;
    UINT64 total;
    dev_->GetCopyableFootprints(&desc, sub, 1, 0, &fp, &row_count, &row_size, &total);
    Alloc a = UploadTexels(total);
    CopyRows(rows, pitch, fp, row_count, row_size, 0, a.cpu);
    fp.Offset = a.offset;
    D3D12_TEXTURE_COPY_LOCATION dst{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    dst.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    src.PlacedFootprint = fp;
    L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}

// the fetch constant's swizzle numbers components as D3D12's component mapping does: 0 to 3, 4 zero, 5 one
UINT ComponentMapping(const xenos::TextureFetch& t) {
    return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(t.swizzle[0], t.swizzle[1], t.swizzle[2], t.swizzle[3]);
}

// the resolve a fetch reads in place of guest memory, null for none
// a 3D or stacked fetch whose fetch constant holds a 2D texture: one layer, sampled as 2D
bool FlatFetch(const TextureBinding& b, const xenos::TextureFetch& t) {
    return b.dimension == uint8_t(xenos::Dimension::D3) && t.dimension == xenos::Dimension::D2 && t.stacked_layers == 1;
}

bool StackedFetch(const TextureBinding& b, const xenos::TextureFetch& t) {
    return t.stacked_layers > 1 && b.dimension <= 2;
}

Resolved* D3D12Backend::FindStackedResolved(const xenos::TextureFetch& t, ShaderStage stage, uint32_t slot) {
    auto levels = xenos::Levels(t);
    if (levels.empty() || !levels[0].face_stride || t.stacked_layers > 64) return nullptr;
    std::array<StackedSlice, 64> slices{};
    std::array<uint64_t, 64> layer_keys{};
    Resolved* first = nullptr;
    for (uint32_t i = 0; i < t.stacked_layers; ++i) {
        uint64_t base = uint64_t(t.base) + uint64_t(i) * levels[0].face_stride;
        if (base > UINT32_MAX) return nullptr;
        uint64_t extra = 0;
        if (ext_) ext_->Sample(uint32_t(base), stage, slot, extra);
        uint64_t key = ResolvedKey(uint32_t(base), extra);
        auto found = resolved_.find(key);
        if (found == resolved_.end()) return nullptr;
        auto& layer = found->second;
        bool blocks = xenos::Info(t.format).block > 1 && layer.copied != int32_t(t.format);
        if (!layer.res || blocks || layer.width != t.width || layer.height != t.height || layer.faces != 1) return nullptr;
        if (!i) first = &layer;
        else if (layer.format != first->format || layer.scale != first->scale) return nullptr;
        slices[i] = {layer.res.Get(), &layer.state, layer.revision};
        layer_keys[i] = key;
    }
    auto source = std::span<const StackedSlice>(slices.data(), t.stacked_layers);
    // Distinct views sharing their first layer may occur in one prepared batch.
    uint64_t cache_key = StackedCacheKey(std::span<const uint64_t>(layer_keys.data(), t.stacked_layers),
                                       t.width, t.height, uint32_t(t.format));
    if (!OnRenderThread()) {
        auto found = stacked_resolved_.find(cache_key);
        return found != stacked_resolved_.end() && found->second.stamp.Matches(source) ? &found->second.texture : nullptr;
    }
    auto& cached = stacked_resolved_[cache_key];
    if (!AssembleStackedTexture(dev_.Get(), L().cl.Get(), source, cached.texture.res, cached.texture.state, cached.stamp,
        [this](ID3D12Resource* r, D3D12_RESOURCE_STATES& state, D3D12_RESOURCE_STATES want) { Transition(r, state, want); },
        [this](ComPtr<ID3D12Resource> old) { Release(std::move(old)); })) return nullptr;
    cached.texture.format = first->format;
    cached.texture.width = t.width;
    cached.texture.height = t.height;
    cached.texture.scale = first->scale;
    cached.texture.faces = t.stacked_layers;
    if (shadow_side_ && stage == ShaderStage::Pixel && slot == 3 && t.format == xenos::TexFormat::k_24_8 &&
        t.stacked_layers == 2 && t.width == 1024 && t.height == 1024) {
        static uint32_t reported_side = 0; // Only the render owner assembles the array.
        static float reported_scale = 0;
        if (reported_side != shadow_side_ || reported_scale != first->scale) {
            const auto physical = cached.texture.res->GetDesc();
            LOGR("D3D12: shadow receiver maps requested=%u actual=%llux%u layers=%u",
                 shadow_side_, static_cast<unsigned long long>(physical.Width),
                 physical.Height, unsigned(physical.DepthOrArraySize));
            reported_side = shadow_side_;
            reported_scale = first->scale;
        }
    }
    return &cached.texture;
}

Resolved* D3D12Backend::FindResolved(const xenos::TextureFetch& t, const TextureBinding& b, ShaderStage stage,
                                     uint32_t slot) {
    if (StackedFetch(b, t)) return FindStackedResolved(t, stage, slot);
    uint64_t key = 0;
    if (ext_) ext_->Sample(t.base, stage, slot, key);
    auto resolved = resolved_.find(WorldResolveKey(t.base, key));
    if (resolved == resolved_.end()) return nullptr;
    // a block compressed fetch never reads a resolve: the address was reused since
    bool blocks = xenos::Info(t.format).block > 1 && resolved->second.copied != int32_t(t.format);
    bool cube = b.dimension == uint8_t(xenos::Dimension::Cube);
    bool fits = resolved->second.faces > 1 ? cube : b.dimension <= 1 || FlatFetch(b, t);
    return fits && !blocks ? &resolved->second : nullptr;
}

void ReadFetch(const State& s, uint32_t index, uint32_t out[6]) {
    for (uint32_t k = 0; k < 6; k++) out[k] = Be32(s.fetch + (index * 6 + k) * 4);
}

// texture dimensions and component conversion for this shader variant
void TextureOptions(const State& s, const ShaderInfo& info, ShaderOptions& opt, TextureWords* words) {
    const uint32_t count = uint32_t(std::min<size_t>(info.textures.size(), kPsTextures));
    if (words) words->count = count;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t local[6];
        uint32_t* fetch = words ? words->data[i] : local;
        if (words) words->slots[i] = info.textures[i].fetch;
        ReadFetch(s, info.textures[i].fetch, fetch);
        const auto t = xenos::DecodeTextureSampling(fetch);
        opt.flat[i] = FlatFetch(info.textures[i], t);
        opt.stacked[i] = StackedFetch(info.textures[i], t);
        opt.stack_filter[i] = uint8_t(t.vol_mag_filter | t.vol_min_filter << 1);
        opt.tex_bias[i] = xenos::SwizzledBiasedMask(t);
    }
}

// what the extension's Sampled makes of each texture the stage binds
void D3D12Backend::TexFlags(const State& s, const ShaderInfo& info, ShaderStage stage, uint8_t flags[32]) {
    for (uint32_t i = 0; i < info.textures.size() && i < 32; i++) {
        uint32_t fetch[6];
        ReadFetch(s, info.textures[i].fetch, fetch);
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        bool resolve = FindResolved(t, info.textures[i], stage, i) != nullptr;
        Texture* tex = resolve ? nullptr : FrameTexture(fetch, t);
        ext_->Sampled(t, resolve, tex ? tex->flags : 0, flags[i]);
    }
}

// a texture view's slot in texture_view_heap_, made the first time any lane wants it
uint32_t D3D12Backend::MakeTextureView(const ViewKey& key, const D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
    std::lock_guard lock(shared_lock_);
    if (texture_views_.size() >= kTextureViews) {
        // Other lanes may still be collecting source handles for a table. Write this view directly.
        if (combined_renderer_ && !OnRenderThread()) return kTextureViews;
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: %u texture views made, starting over", kTextureViews);
        texture_views_.clear();
        texture_view_resets_++;
    }
    Lane& lane = L();
    if (lane.view_resets != texture_view_resets_) {
        lane.texture_views.clear();
        lane.view_resets = texture_view_resets_;
    }
    auto [view, added] = texture_views_.try_emplace(key, uint32_t(texture_views_.size()));
    if (added) {
        ID3D12Resource* res = key.fits ? key.tex->res.Get() : nullptr;
        dev_->CreateShaderResourceView(res, &v, TextureView(view->second));
    }
    lane.texture_views.emplace(key, view->second);
    return view->second;
}

Shown D3D12Backend::FillTextureView(const TextureBinding& b, const uint32_t fetch[6], const xenos::TextureFetch& t,
                                    uint32_t at, ShaderStage stage, uint32_t slot, bool& authored_mips,
                                    D3D12_CPU_DESCRIPTOR_HANDLE* source) {
    if (source) *source = {};
    authored_mips = false;
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Shader4ComponentMapping = ComponentMapping(t);
    if (Resolved* found = FindResolved(t, b, stage, slot)) {
        Resolved& r = *found;
        Transition(r.res.Get(), r.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        v.Format = r.format;
        v.ViewDimension = StackedFetch(b, t) ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY :
            r.faces > 1 ? D3D12_SRV_DIMENSION_TEXTURECUBE : D3D12_SRV_DIMENSION_TEXTURE2D;
        if (StackedFetch(b, t)) {
            v.Texture2DArray.MipLevels = 1;
            v.Texture2DArray.ArraySize = r.faces;
        } else if (r.faces > 1) {
            v.TextureCube.MipLevels = 1;
        } else {
            v.Texture2D.MipLevels = 1;
        }
        dev_->CreateShaderResourceView(r.res.Get(), &v, ViewCpu(at));
        return {r.res.Get(), &r.state};
    }
    Texture* tex = FrameTexture(fetch, t);
    if (tex && tex->swap) tex = tex->swap;
    v.Format = tex ? tex->format : DXGI_FORMAT_R8G8B8A8_UNORM;
    bool flat = FlatFetch(b, t);
    bool stacked = StackedFetch(b, t);
    if (stacked) {
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        v.Texture2DArray.MipLevels = tex ? tex->levels : 1;
        v.Texture2DArray.ArraySize = t.stacked_layers;
    } else switch (flat ? uint8_t(xenos::Dimension::D2) : b.dimension) {
        case 2:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            v.Texture3D.MipLevels = tex ? tex->levels : 1;
            break;
        case 3:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
            v.TextureCube.MipLevels = tex ? tex->levels : 1;
            break;
        default:
            v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            v.Texture2D.MipLevels = tex ? tex->levels : 1;
            break;
    }
    // a fetch whose texture the host cannot hold reads zero, as does a dimension the texture lacks
    bool fits = tex && (b.dimension != 3 || t.dimension == xenos::Dimension::Cube) &&
                (b.dimension != 2 || t.dimension == xenos::Dimension::D3 || flat || stacked);
    if (fits) Transition(tex->res.Get(), tex->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    // made once, copied after
    ViewKey key{tex, uint32_t(b.dimension) | uint32_t(stacked) << 8, v.Shader4ComponentMapping, fits};
    Lane& lane = L();
    if (lane.view_resets != texture_view_resets_) {
        lane.texture_views.clear();
        lane.view_resets = texture_view_resets_;
    }
    auto kept = lane.texture_views.find(key);
    uint32_t view = kept != lane.texture_views.end() ? kept->second : MakeTextureView(key, v);
    if (view == kTextureViews) dev_->CreateShaderResourceView(fits ? tex->res.Get() : nullptr, &v, ViewCpu(at));
    else if (source) *source = TextureView(view);
    else dev_->CopyDescriptorsSimple(1, ViewCpu(at), TextureView(view), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (!fits) return {};
    authored_mips = tex->levels > 1;
    return {tex->res.Get(), &tex->state};
}

// the fetch constant's filters, overridden by the instruction's where it sets them
D3D12_SAMPLER_DESC D3D12Backend::SamplerDesc(const TextureBinding& b, const uint32_t fetch[6],
                                             const xenos::TextureFetch& t, int sharpness) const {
    uint32_t mag = b.mag != kFilterFromFetch ? b.mag : t.mag_filter;
    uint32_t min = b.min != kFilterFromFetch ? b.min : t.min_filter;
    uint32_t mip = b.mip != kFilterFromFetch ? b.mip : t.mip_filter;
    // the setting, on linear mipped textures only: depth maps and resolves keep their own filter
    bool mipped = t.mip_base && t.mip_max && mip != 2;
    // 0 off, else 2 to 16 as a level of 2 to 5
    uint32_t level = std::min<uint32_t>(std::bit_width(std::max(app::Get().aniso, 1u)), 5);
    uint32_t aniso = (min & 1) && mipped ? level : 0;
    D3D12_SAMPLER_DESC d{};
    if (aniso > 1) {
        d.Filter = D3D12_FILTER_ANISOTROPIC;
        d.MaxAnisotropy = 1u << (aniso - 1);
    } else {
        d.Filter = D3D12_ENCODE_BASIC_FILTER(min & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             mag & 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             mip == 1 ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT,
                                             D3D12_FILTER_REDUCTION_TYPE_STANDARD);
    }
    d.AddressU = AddressMode(t.clamp[0]);
    d.AddressV = AddressMode(t.clamp[1]);
    d.AddressW = AddressMode(t.clamp[2]);
    // fetch dword 5 bits 0 and 1: black, white, then the two YCbCr blacks
    static constexpr float kBorders[4][4] = {{0, 0, 0, 0}, {1, 1, 1, 1}, {0.5f, 0, 0.5f, 0}, {0, 0.5f, 0.5f, 0}};
    const float(&border)[4] = kBorders[fetch[5] & 3];
    std::copy(std::begin(border), std::end(border), d.BorderColor);
    d.MipLODBias = std::clamp(MaterialLodBias(t, mip, sharpness), D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX);
    if (sharpness && d.MipLODBias != t.lod_bias / 32.0f) {
        static std::atomic<unsigned> reported{};
        const unsigned bit = sharpness > 0 ? 1u : 2u;
        if (!(reported.load(std::memory_order_relaxed) & bit) &&
            !(reported.fetch_or(bit, std::memory_order_relaxed) & bit))
            LOGR("D3D12: world material sampler slot=%u original_bias=%.3f applied_bias=%.3f mips=%u..%u",
                 b.fetch, t.lod_bias / 32.0f, d.MipLODBias, t.mip_min, t.mip_max);
    }
    d.MinLOD = float(t.mip_min);
    // the base map filter samples level mip_min alone
    d.MaxLOD = mip == 2 ? float(t.mip_min) + 0.25f : float(t.mip_max);
    return d;
}

// a full sampler heap waits for the GPU only while the next one is still in use
void D3D12Backend::NextSamplerHeap() {
    sampler_fences_[sampler_at_] = fence_value_ + 1;  // the next Submit's fence
    sampler_at_ = (sampler_at_ + 1) % kSamplerHeaps;
    if (sampler_fences_[sampler_at_] > fence_value_) {
        Submit(true);
    } else {
        WaitFence(sampler_fences_[sampler_at_]);
    }
    sampler_heap_ = sampler_heaps_[sampler_at_];
    sampler_sets_.clear();
    samplers_used_ = 0;
    sampler_switches_++;
    Begin();  // binds the new heap, dropping tables made with the old one
}

// the first of n samplers made for descs in a row, found again for the same descs
uint32_t D3D12Backend::SamplerRun(const D3D12_SAMPLER_DESC* descs, uint32_t n) {
    uint64_t key = Hash64(descs, n * sizeof(D3D12_SAMPLER_DESC), n);
    Lane& lane = L();
    if (lane.sampler_switches != sampler_switches_) {
        lane.sampler_sets.clear();
        lane.sampler_switches = sampler_switches_;
    }
    auto kept = lane.sampler_sets.find(key);
    if (kept != lane.sampler_sets.end()) return kept->second;
    std::lock_guard lock(shared_lock_);
    auto it = sampler_sets_.find(key);
    if (it == sampler_sets_.end()) {
        if (samplers_used_ + n > kSamplerCount) {
            // a batch draws with the heap bound before it, which Prepare filled
            if (!OnRenderThread()) return 0;
            NextSamplerHeap();
            lane.sampler_sets.clear();
            lane.sampler_switches = sampler_switches_;
        }
        D3D12_CPU_DESCRIPTOR_HANDLE cpu = sampler_heap_->GetCPUDescriptorHandleForHeapStart();
        for (uint32_t i = 0; i < n; i++) {
            dev_->CreateSampler(&descs[i], {cpu.ptr + SIZE_T(samplers_used_ + i) * sampler_inc_});
        }
        it = sampler_sets_.emplace(key, samplers_used_).first;
        samplers_used_ += n;
    }
    lane.sampler_sets.emplace(key, it->second);
    return it->second;
}

D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::SamplerTable(uint32_t first) const {
    return {sampler_heap_->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(first) * sampler_inc_};
}

// copied from the ready made ones, count at most kPsTextures
void D3D12Backend::NullViews(uint32_t first, uint32_t count) {
    if (count) dev_->CopyDescriptorsSimple(count, ViewCpu(first), CopyView(0), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
}

// a table with texture views from slot first on and their samplers; slots past the shader's hold null views
uint32_t D3D12Backend::BindTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t first,
                                    uint32_t slots, uint32_t* samplers, bool& made, const TextureWords* words) {
    uint32_t used = std::min<uint32_t>(uint32_t(info.textures.size()), slots);
    Table t;
    t.info = &info;
    t.material = MaterialTextures(s, stage == ShaderStage::Pixel, texture_sharpness_);
    t.aniso = app::Get().aniso;
    const uint32_t (*fetch)[6] = t.fetch;
    if (words && words->Matches(info, used)) fetch = words->data;
    else for (uint32_t i = 0; i < used; i++) ReadFetch(s, info.textures[i].fetch, t.fetch[i]);
    size_t fetch_bytes = used * sizeof(t.fetch[0]);
    made = false;
    // the shader and fetch constants of the stage's last draw: its tables again. An extension may pick by pass.
    uint32_t side = stage == ShaderStage::Vertex ? 0 : 1;
    Binds::Stage& kept = L().binds.stages[side];
    bool same = !ext_ && kept.info == &info && kept.aniso == t.aniso && kept.material == t.material;
    if (same && std::memcmp(kept.fetch, fetch, fetch_bytes) == 0) {
        std::copy_n(kept.samplers, used, samplers);
        return kept.table;
    }
    // or the tables an earlier draw made for them
    uint64_t key = Hash64(fetch, fetch_bytes, uint64_t(uintptr_t(&info)) + t.aniso);
    auto found = L().tables[side].find(key);
    bool hit = !ext_ && found != L().tables[side].end() && found->second.info == &info &&
               found->second.aniso == t.aniso && found->second.material == t.material &&
               std::memcmp(found->second.fetch, fetch, fetch_bytes) == 0;
    if (hit) {
        for (uint32_t i = 0; i < used; i++) {
            const Shown& shown = found->second.shown[i];
            if (shown.res) Transition(shown.res, *shown.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        }
        t.table = found->second.table;
        std::copy_n(found->second.samplers, used, t.samplers);
    } else {
        made = true;
        t.table = AllocViews(first + slots);
        if (diag::Perf()) ++L().perf.table_allocations[side];
        if (fetch != t.fetch) std::memcpy(t.fetch, fetch, fetch_bytes);
        // Workers have reserved descriptor space and cannot switch sampler heaps mid-table.
        // Short tables fit the direct-copy cost on the measured 16- and 32-slot heaps.
        const bool gather = used >= 9 && combined_renderer_ && !ext_ && !cap_ && !OnRenderThread();
        D3D12_CPU_DESCRIPTOR_HANDLE sources[kPsTextures + 1];
        UINT lengths[kPsTextures + 1];
        bool ordinary = gather;
        for (uint32_t i = 0; i < used; i++) {
            const TextureBinding& b = info.textures[i];
            bool authored_mips;
            const auto decoded = xenos::DecodeTextureFetch(t.fetch[i]);
            t.shown[i] = FillTextureView(b, t.fetch[i], decoded, t.table + first + i, stage, i, authored_mips,
                                         gather ? &sources[i] : nullptr);
            if (gather) {
                ordinary &= sources[i].ptr != 0;
                lengths[i] = 1;
            }
            D3D12_SAMPLER_DESC d = SamplerDesc(b, t.fetch[i], decoded, authored_mips ? t.material.For(b.fetch) : 0);
            t.samplers[i] = SamplerRun(&d, 1);
        }
        if (ordinary) {
            UINT ranges = used;
            if (used < slots) {
                sources[ranges] = CopyView(0);
                lengths[ranges++] = slots - used;
            }
            const auto to = ViewCpu(t.table + first);
            dev_->CopyDescriptors(1, &to, &slots, ranges, sources, lengths, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        } else {
            // Resolved or overflow views were created in place, so leave those slots untouched.
            if (gather) {
                for (uint32_t i = 0; i < used; ++i) {
                    if (sources[i].ptr) dev_->CopyDescriptorsSimple(1, ViewCpu(t.table + first + i), sources[i],
                                                                   D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                }
            }
            NullViews(t.table + first + used, slots - used);
        }
        if (!ext_) L().tables[side][key] = t;
    }
    kept.info = &info;
    kept.material = t.material;
    kept.aniso = t.aniso;
    std::memcpy(kept.fetch, fetch, fetch_bytes);
    kept.table = t.table;
    std::copy_n(t.samplers, used, kept.samplers);
    std::copy_n(t.samplers, used, samplers);
    return t.table;
}

// Draws

// RB_DEPTHCONTROL bits the pipeline reads; the unread ones made a pipeline per value
uint32_t PipelineDepthControl(uint32_t c) {
    uint32_t used = 0;
    if (Bits(c, 1, 1)) used |= 0x76;
    if (Bits(c, 0, 1)) used |= Bits(c, 7, 1) ? 0xFFFFFF81 : 0x000FFF01;
    return c & used;
}

void D3D12Backend::FillKeyStates(const State& s, float scale, PipelineKey& k) const {
    for (uint32_t i = 0; i < 4; i++) k.blend[i] = s.Reg(i == 0 ? kRbBlendControl0 : kRbBlendControl1 + i - 1);
    k.color_mask = s.Reg(kRbColorMask);
    k.color_control = s.Reg(kRbColorControl) & 0x10;
    k.depth_control = PipelineDepthControl(s.Reg(kRbDepthControl));
    uint32_t sr = s.Reg(kRbStencilRefMask);
    if (Bits(k.depth_control, 0, 1)) k.stencil = Bits(sr, 8, 8) | Bits(sr, 16, 8) << 8;
    k.su_mode = s.Reg(kPaSuScModeCntl) & 0x9FFF;
    if (Bits(k.su_mode, 11, 2)) {
        // the console's slope is per sixteenth of a guest pixel, the host's per host pixel
        k.poly_offset[0] = s.RegF(kPaSuPolyOffsetFrontScale) / 16 * scale;
        k.poly_offset[1] = s.RegF(kPaSuPolyOffsetFrontScale + 1);
    }
}

// A worker records one list against the owner's prepared targets. Rebind and Unbind clear the cached pointers.
bool D3D12Backend::BindDrawTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b) {
    if (OnRenderThread()) return BindTargets(s, ps, k, b);
    auto& kept = L().binds.worker_targets;
    std::array<uint32_t, 13> key;
    std::copy_n(s.regs + (kRbSurfaceInfo - kRegFirst), 6, key.begin());
    key[6] = s.Reg(kRbColorMask);
    key[7] = s.Reg(kRbDepthControl) & 7;
    key[8] = ps.exports;
    key[9] = TargetWidth(s);
    key[10] = TargetHeight(s);
    key[11] = key[7] ? std::bit_cast<uint32_t>(ShadowScale(s)) : 0;
    key[12] = NativeColor(s);
    if (L().binds.valid && kept.bound.w && kept.key == key) {
        b = kept.bound;
        std::copy_n(kept.rt_formats, 4, k.rt_formats);
        k.ds_format = kept.ds_format;
        k.samples = kept.samples;
        return true;
    }
    kept.bound.w = 0;
    if (!BindTargets(s, ps, k, b)) return false;
    if (ps.exports == (s.ps ? s.ps->info.exports : 0) && TargetsReadyForAppend(s)) {
        kept.key = key;
        kept.bound = b;
        std::copy_n(k.rt_formats, 4, kept.rt_formats);
        kept.ds_format = k.ds_format;
        kept.samples = k.samples;
    }
    return true;
}

// the colour targets the pixel shader writes and the mask lets through, and the depth target when tested
bool D3D12Backend::BindTargets(const State& s, const ShaderInfo& ps, PipelineKey& k, Bound& b) {
    uint32_t height = TargetHeight(s);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[4];
    uint32_t count = 0;
    b = {TargetWidth(s), height, scale_};
    k.samples = HostSamples(SurfaceSamples(s));
    for (uint32_t i = 0; i < 4; i++) {
        if (!(ps.exports >> i & 1) || !Bits(s.Reg(kRbColorMask), 4 * i, 4)) continue;
        Target* t = ColorTarget(s, i, height);
        if (!t) continue;
        ApplySpanClear(*t);
        Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!b.rt) b.rt = t;
        if (i == 0) b.rt0 = t;
        k.rt_formats[i] = t->fmt;
        while (count < i) {
            k.rt_formats[count] = kNullRtvFormat;
            rtv[count++] = Rtv(kNullRtv);
        }
        rtv[count++] = Rtv(t->view);
    }
    Target* ds = nullptr;
    if (Bits(s.Reg(kRbDepthControl), 0, 3)) {
        ds = DepthTarget(s, height);
        if (ds) {
            ApplySpanClear(*ds);
            Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            k.ds_format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        }
    }
    if (!count && !ds) return false;
    b.ds = ds;
    b.scale = b.rt ? b.rt->scale : ds->scale;
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = ds ? Dsv(ds->view) : D3D12_CPU_DESCRIPTOR_HANDLE{};
    TargetViews views;
    for (uint32_t i = 0; i < count; i++) views.rtv[i] = rtv[i].ptr;
    views.dsv = dsv.ptr;
    if (Latch(L().binds.targets, views)) {
        L().cl->OMSetRenderTargets(count, count ? rtv : nullptr, FALSE, ds ? &dsv : nullptr);
    }
    return true;
}

// the title's viewport over a w x h target: window = ndc * scale + offset, mapped to the host's ndc
void D3D12Backend::FillDrawConstants(const State& s, const Bound& b, DrawConstants& c) const {
    float w = float(b.w);
    float h = float(b.h);
    uint32_t vte = s.Reg(kPaClVteCntl);
    auto vp = [&](uint32_t i, float fallback) { return Bits(vte, i, 1) ? s.RegF(kPaClVportXScale + i) : fallback; };
    float xs = vp(0, 1);
    float xo = vp(1, 0);
    float ys = vp(2, 1);
    float yo = vp(3, 0);
    float zs = vp(4, 1);
    float zo = vp(5, 0);
    if (Bits(s.Reg(kPaSuScModeCntl), 16, 1)) {
        uint32_t wo = s.Reg(kPaScWindowOffset);
        xo += float(SignedBits(wo, 0, 15));
        yo += float(SignedBits(wo, 16, 15));
    }
    // Direct3D 9's integer pixel centres need half a guest pixel before resolution scaling. A half-host-pixel
    // shift clips the last row/column of scaled fullscreen quads; interpolator compensation cannot restore coverage.
    bool whole_centres = !Bits(s.Reg(kPaSuVtxCntl), 0, 1);
    if (whole_centres) {
        xo += 0.5f;
        yo += 0.5f;
    }
    c = {};
    c.ndc_scale[0] = xs * 2 / w;
    c.ndc_scale[1] = -ys * 2 / h;
    c.ndc_scale[2] = zs;
    c.ndc_offset[0] = xo * 2 / w - 1;
    c.ndc_offset[1] = 1 - yo * 2 / h;
    c.ndc_offset[2] = zo;
    uint32_t cc = s.Reg(kRbColorControl);
    c.alpha_func = Bits(cc, 3, 1) ? Bits(cc, 0, 3) : 7;
    c.alpha_ref = s.RegF(kRbAlphaRef);
    c.vpos_scale = 1 / b.scale;
    c.vtx_fmt = Bits(vte, 8, 3);
    // bits 0 to 5 enable the user planes, 16 turns clipping off
    uint32_t clip = s.Reg(kPaClClipCntl);
    for (uint32_t i = 0; i < 6; i++) {
        bool on = Bits(clip, i, 1) && !Bits(clip, 16, 1);
        if (on) std::memcpy(c.clip[i], s.clip_planes[i], sizeof(c.clip[i]));
    }
}

// the window scissor in the target's pixels, within w x h
Rect D3D12Backend::GuestScissor(const State& s, uint32_t w, uint32_t h) const {
    uint32_t tl = s.Reg(kPaScWindowScissorTl);
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    int32_t x1 = Bits(tl, 0, 15);
    int32_t y1 = Bits(tl, 16, 15);
    int32_t x2 = Bits(br, 0, 15);
    int32_t y2 = Bits(br, 16, 15);
    if (!Bits(tl, 31, 1)) {
        uint32_t wo = s.Reg(kPaScWindowOffset);
        x1 += SignedBits(wo, 0, 15);
        x2 += SignedBits(wo, 0, 15);
        y1 += SignedBits(wo, 16, 15);
        y2 += SignedBits(wo, 16, 15);
    }
    // a draw predicated to some tiles covers only them
    const Rect& p = s.predicated;
    if (p.x2 > p.x1) {
        x1 = std::max(x1, p.x1);
        y1 = std::max(y1, p.y1);
        x2 = std::max(std::min(x2, p.x2), x1);
        y2 = std::max(std::min(y2, p.y2), y1);
    }
    auto clamp = [](int32_t v, uint32_t limit) { return std::clamp(v, 0, int32_t(limit)); };
    return {clamp(x1, w), clamp(y1, h), clamp(x2, w), clamp(y2, h)};
}

// a pixel is in the rect when its centre is, as the scaled geometry rasterizes, so tiles meet without a gap
D3D12_RECT D3D12Backend::HostRect(const Rect& r, float scale) const {
    const auto host = HostPixelRect(r, scale);
    return {host.x1, host.y1, host.x2, host.y2};
}

// the topology of a primitive type the host draws as the title gives it; false for the ones made lists
// Only prepared worker draws have no intervening blits, extensions or capture submissions.
// Bound every allocation, independent of cache hits, using already-owned metadata (no index scan).
// Shared immutable draw uploads. Workers read published entries; only their joined owner publishes or resets.
const DrawUpload* D3D12Backend::FindDrawUpload(const DrawUploadKey& key) const {
    const size_t first = DrawUploadSlot(key);
    bool vacant = false;
    for (size_t i = 0; i < kDrawUploadWays; ++i) {
        const DrawUpload& entry = draw_uploads_[first + i];
        if (entry.generation != draw_upload_generation_) vacant = true;
        else if (entry.key == key) return &entry;
    }
    if (diag::Perf()) ++L().perf.shared_misses[vacant ? 0 : 1];
    return nullptr;
}

void D3D12Backend::BindDrawUpload(const DrawUpload& upload, D3D12_PRIMITIVE_TOPOLOGY& topology,
                                 uint32_t& count, uint32_t& min, uint32_t& max) {
    topology = upload.topology;
    count = upload.count;
    min = upload.min;
    max = upload.max;
    L().index_view = upload.indices;
    L().cl->IASetIndexBuffer(&upload.indices);
}

void D3D12Backend::RememberDrawUpload(const DrawUploadKey& key, D3D12_PRIMITIVE_TOPOLOGY topology,
                                     uint32_t count, uint32_t min, uint32_t max,
                                     D3D12_GPU_VIRTUAL_ADDRESS fetch, const State* tile) {
    Lane& lane = L();
    if (lane.pending_upload_count == lane.pending_uploads.size() || !lane.stream_upload_valid ||
        !count || count > UINT32_MAX / 4 || min > max || !lane.vertex_chunk || !lane.vertex_size) return;
    const uint64_t fetch_bytes = std::max<size_t>(key.info->fetches.size(), 1) * sizeof(VertexFetchConstant);
    const UploadChunks& ring = LaneRing();
    const bool raw_owned = std::any_of(ring.list.begin(), ring.list.end(), [&](const UploadChunk& chunk) {
        return chunk.res.Get() == lane.vertex_chunk && chunk.size == lane.vertex_size;
    });
    const bool native16 = (key.index_format & kNativeStrip16) != 0;
    if (!raw_owned || fetch_bytes > kConstBytes || lane.index_view.SizeInBytes != count * (native16 ? 2u : 4u) ||
        lane.index_view.Format != (native16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT) ||
        !ContainsUpload(ring, lane.index_view.BufferLocation, lane.index_view.SizeInBytes) ||
        !ContainsUpload(ring, fetch, fetch_bytes)) return;
    if (lane.lifetime_events) lifetime_->pending[lane.lifetime_lane][lane.pending_upload_count].Save(
        lane.stream_consts, draw_upload_generation_);
    lane.pending_uploads[lane.pending_upload_count++] = {key, draw_upload_generation_, lane.vertex_chunk,
        lane.vertex_size, lane.stream_upload_bytes, lane.index_view, topology, count, min, max, fetch};
    // Only the same retained command can revisit this entry. Tile localization changes the draw CB, not floats.
    if (tile && combined_renderer_ && !lane.lifetime_events && !ext_ && !layered_recording_) {
        auto& entry = lane.pending_uploads[lane.pending_upload_count - 1];
        auto save = [&](uint32_t root, const Shader* shader) {
            const auto gpu = lane.const_gpu[root];
            if (shader && ContainsUpload(ring, gpu, FloatUploadBytes(shader->info.constants)))
                entry.floats[root] = {shader, gpu};
        };
        save(kRootVsConsts, tile->vs);
        save(kRootPsConsts, tile->ps);
    }
}

void D3D12Backend::PublishDrawUploads(size_t lanes) {
    for (size_t i = 1; i <= lanes; ++i) {
        Lane& lane = *lanes_[i];
        for (size_t j = 0; j < lane.pending_upload_count; ++j) {
            const DrawUpload& entry = lane.pending_uploads[j];
            if (entry.generation != draw_upload_generation_) continue;
            const size_t first = DrawUploadSlot(entry.key);
            size_t same = kDrawUploadWays, stale = kDrawUploadWays;
            for (size_t way = 0; way < kDrawUploadWays; ++way) {
                const DrawUpload& held = draw_uploads_[first + way];
                if (held.generation != draw_upload_generation_) {
                    if (stale == kDrawUploadWays) stale = way;
                } else if (held.key == entry.key) {
                    same = way;
                    break;
                }
            }
            uint8_t& next = draw_upload_next_[first / kDrawUploadWays];
            const bool replace = same == kDrawUploadWays && stale == kDrawUploadWays;
            const size_t way = same != kDrawUploadWays ? same : stale != kDrawUploadWays ? stale : next;
            draw_uploads_[first + way] = entry;
            if (lane.lifetime_events) lifetime_->published[first + way] = lifetime_->pending[i][j];
            // Repeated publication updates in place; only a new key advances this set's bounded FIFO.
            if (same == kDrawUploadWays) next = uint8_t((way + 1) % kDrawUploadWays);
            if (diag::Perf()) {
                ++lane.perf.shared_published;
                lane.perf.shared_replaced += replace;
            }
        }
        lane.pending_upload_count = 0;
    }
}

void D3D12Backend::InvalidateDrawUploads() {
    if (parent_upload_probe_) parent_upload_probe_->Invalidate();
    // Called before any chunk is reset or released, including mid-frame synchronous submissions.
    if (++draw_upload_generation_ == 0) {
        for (DrawUpload& entry : draw_uploads_) entry.generation = 0;
        draw_upload_generation_ = 1;
    }
    for (auto& lane : lanes_) {
        lane->pending_upload_count = 0;
        lane->replayed[0] = lane->replayed[1] = {};
    }
}

bool D3D12Backend::DrawViewsFit(size_t count, size_t lanes) const {
    if (!lanes || lanes >= lanes_.size() || count > SIZE_MAX / lanes) return false;
    for (size_t i = 0; i < lanes; ++i) {
        const Lane& lane = *lanes_[i + 1];
        const uint32_t used = lane.views[frame_ % kFrames];
        const size_t draws = (i + 1) * count / lanes - i * count / lanes;
        if (used > lane.view_count || draws > (lane.view_count - used) / kDrawViews) return false;
    }
    return true;
}

uint64_t DrawUploadRoom(const DrawArgs& a, const ShaderInfo& vs, bool prepared_worker) {
    // Fenced draws borrow payload bytes, but their stream descriptors stay fixed during recording.
    // The bound uses declared extents even when indices change or a kept upload misses.
    const bool bounded_source = a.fenced ? a.snapshot == 0 : a.snapshot != 0;
    if (!prepared_worker || !bounded_source || vs.unknown || vs.memexport ||
        (!a.streams && !vs.fetches.empty()) || vs.fetches.size() > kConstBytes / sizeof(VertexFetchConstant))
        return kDrawUploads;
    uint64_t indices = a.count;
    switch (a.prim) {
        case kPrimPointList: case kPrimLineList: case kPrimLineStrip:
        case kPrimTriangleList: case kPrimTriangleStrip: break;
        case kPrimLineLoop: if (indices) ++indices; break;
        case kPrimTriangleFan: if (indices >= 3) indices = (indices - 2) * 3; break;
        case kPrimQuadList: if (indices >= 4) indices = (indices / 4) * 6; break;
        default: return kDrawUploads;
    }
    // Two full float banks; flow/draw data plus all five CB alignment gaps fit in the third bank.
    // Fetch payload is separate. Keep this assertion tied to the actual production constant structures.
    static_assert(sizeof(FlowConstants) + sizeof(DrawConstants) + 5 * (kCbAlign - 1) <= kConstBytes);
    uint64_t bytes = 3 * kConstBytes + std::max<size_t>(vs.fetches.size(), 1) * sizeof(VertexFetchConstant) +
                     indices * 4 + 3;
    if (bytes > kDrawUploads) return kDrawUploads;
    for (size_t i = 0; i < vs.fetches.size(); ++i) {
        const StreamFetch& sf = a.streams[i];
        if (sf.size < sf.first || (!sf.data && sf.size != sf.first)) return kDrawUploads;
        const uint32_t stride = std::max(sf.fetch.stride, 4u);
        bool shared = false;
        for (size_t j = 0; j < i; ++j)
            shared |= a.streams[j].data == sf.data && std::max(a.streams[j].fetch.stride, 4u) == stride;
        if (shared) continue;
        bytes += std::max<uint64_t>(uint64_t(sf.size) - sf.first, 16) + 15;
        // Oversized/unsupported draws retain the original reservation and existing execution behavior.
        // This is not a new draw-size limit: no data is truncated and no draw is rejected here.
        if (bytes > kDrawUploads) return kDrawUploads;
    }
    return bytes;
}

constexpr size_t kBalancedDraws = 512;

// Metadata-only work estimate, not a reservation or a promise of copied bytes. Unknown/borrowed inputs
// retain a fixed cost; the actual draw still applies its original upload, cache and allocation rules.
uint64_t BatchDrawCost(const State& s, const DrawArgs& a) {
    constexpr uint64_t kFixed = 16 * 1024;
    if (!s.vs || a.fenced || !a.snapshot) return kFixed;
    const uint64_t bytes = DrawUploadRoom(a, s.vs->info, true);
    return kFixed + (bytes == kDrawUploads ? 0 : bytes);
}

// Nearest cumulative-cost cuts, with at least one draw per lane. Failure leaves the caller's cuts intact.
bool BalanceDrawCuts(std::span<const uint64_t> costs, std::span<size_t> cuts) {
    const size_t count = costs.size();
    if (count > kBalancedDraws || cuts.size() < 3 || cuts.size() > count + 1) return false;
    const size_t lanes = cuts.size() - 1;
    std::array<uint64_t, kBalancedDraws + 1> prefix;
    prefix[0] = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!costs[i] || costs[i] > UINT64_MAX - prefix[i]) return false;
        prefix[i + 1] = prefix[i] + costs[i];
    }
    cuts[0] = 0;
    for (size_t i = 1; i < lanes; ++i) {
        // Division before multiplication also handles totals close to UINT64_MAX.
        const uint64_t remainder = (prefix[count] % lanes) * i;
        const uint64_t target = (prefix[count] / lanes) * i + remainder / lanes;
        const uint64_t fraction = remainder % lanes;
        const size_t first = cuts[i - 1] + 1, last = count - (lanes - i);
        size_t at = first;
        while (at < last && (prefix[at] < target || (prefix[at] == target && fraction))) ++at;
        if (at > first && prefix[at] >= target) {
            const uint64_t lower = target - prefix[at - 1], upper = prefix[at] - target;
            if ((lower == upper && !fraction) ||
                (lower < upper && (upper - lower > 1 || 2 * fraction <= lanes))) --at;
        }
        cuts[i] = at;
    }
    cuts[lanes] = count;
    return true;
}

// Estimate only the leading owned stream. A cache hit or a smaller actual range can
// change the estimate, never the upload itself. Skip already even or light groups.
bool UploadDrawCuts(std::span<const std::pair<const State*, const DrawArgs*>> draws,
                    std::span<const size_t> original, std::span<size_t> candidate) {
    if (draws.size() != kBalancedDraws || original.size() != candidate.size() || original.size() < 3 ||
        original.size() > draws.size() + 1 || original.front() || original.back() != draws.size() ||
        !std::is_sorted(original.begin(), original.end())) return false;
    constexpr uint64_t fixed = 32 * 1024;
    std::array<uint64_t, kBalancedDraws> costs;
    uint64_t total = 0;
    for (size_t i = 0; i < draws.size(); ++i) {
        auto [s, a] = draws[i];
        uint64_t bytes = 0;
        if (a->snapshot && a->vertex_parent && !a->fenced && a->streams && s->vs &&
            !s->vs->info.fetches.empty() && !s->vs->info.unknown && !s->vs->info.memexport) {
            const StreamFetch& stream = a->streams[0];
            if (stream.data && stream.size > stream.first && stream.size - stream.first >= 64 * 1024)
                bytes = stream.size - stream.first;
        }
        total += bytes;
        costs[i] = fixed + bytes;
    }
    if (total < 8 * 1024 * 1024) return false;
    auto peak = [&](std::span<const size_t> cuts) {
        uint64_t largest = 0;
        for (size_t i = 1; i < cuts.size(); ++i) {
            uint64_t work = 0;
            for (size_t j = cuts[i - 1]; j < cuts[i]; ++j) work += costs[j];
            largest = std::max(largest, work);
        }
        return largest;
    };
    const uint64_t before = peak(original);
    return before * (original.size() - 1) * 4 >= (total + draws.size() * fixed) * 5 &&
           BalanceDrawCuts(costs, candidate) && peak(candidate) * 5 <= before * 4;
}

bool DirectTopology(uint32_t prim, D3D12_PRIMITIVE_TOPOLOGY& topo) {
    switch (prim) {
        case kPrimPointList: topo = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; return true;
        case kPrimLineList: topo = D3D_PRIMITIVE_TOPOLOGY_LINELIST; return true;
        case kPrimLineStrip: topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; return true;
        case kPrimTriangleList: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; return true;
        case kPrimTriangleStrip: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; return true;
        default: return false;
    }
}

struct IndexRange {
    uint32_t min;
    uint32_t max;
};

// Preserve each index and the all-ones cut at the host width; return the range excluding cuts.
template<class Index>
IndexRange CopyIndices16(const uint8_t* in, uint32_t count, bool swap, Index* out) {
    uint16_t lo = 0xFFFF;
    uint16_t hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t v;
        std::memcpy(&v, in + i * 2, 2);
        v = swap ? __builtin_bswap16(v) : v;
        bool cut = v == 0xFFFF;
        lo = std::min(lo, v);
        hi = std::max(hi, uint16_t(cut ? 0 : v));
        out[i] = cut ? Index(UINT32_MAX) : Index(v);
    }
    return {lo, hi};
}

template <class Swap>
IndexRange CopyIndices32(const uint8_t* in, uint32_t count, Swap swap, uint32_t* out) {
    uint32_t lo = UINT32_MAX;
    uint32_t hi = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t v;
        std::memcpy(&v, in + i * 4, 4);
        v = swap(v);
        bool cut = v == 0xFFFF || v == 0xFFFFFFFF;
        lo = std::min(lo, cut ? UINT32_MAX : v);
        hi = std::max(hi, cut ? 0u : v);
        out[i] = v;
    }
    return {lo, hi};
}

IndexRange CopyIndices32(const uint8_t* in, uint32_t count, xenos::Endian e, uint32_t* out) {
    auto swap8in16 = [](uint32_t v) { return (v & 0xFF00FF00u) >> 8 | (v & 0x00FF00FFu) << 8; };
    auto swap8in32 = [](uint32_t v) { return __builtin_bswap32(v); };
    auto swap16in32 = [](uint32_t v) { return v >> 16 | v << 16; };
    auto none = [](uint32_t v) { return v; };
    switch (e) {
        case xenos::Endian::Swap8In16: return CopyIndices32(in, count, swap8in16, out);
        case xenos::Endian::Swap8In32: return CopyIndices32(in, count, swap8in32, out);
        case xenos::Endian::Swap16In32: return CopyIndices32(in, count, swap16in32, out);
        default: return CopyIndices32(in, count, none, out);
    }
}

// the title's indices straight into the upload ring, byte order fixed
bool D3D12Backend::UploadDirectIndices(const DrawArgs& a, uint32_t& min, uint32_t& max, bool native16, bool mapped) {
    // Combined commands run once, but mapped actor strips may share immutable
    // index slices under one parent. Their vertex mapping is not the index ring.
    const bool shared = a.shared_indices && mapped && world_single_submission_ && native16 &&
        a.vertex_parent && a.snapshot && !a.fenced;
    const uint64_t id = shared ? a.vertex_parent : a.snapshot;
    const uint64_t epoch = shared ? L().upload_epoch : L().snapshot_storage_epoch;
    const auto* chunk = L().vertex_chunk;
    if (shared) {
        const auto& ring = LaneRing();
        chunk = ring.at < ring.list.size() ? ring.list[ring.at].res.Get() : nullptr;
    }
    // Keep parent keys disjoint from per-command snapshot keys.
    const uint64_t format = IndexFormatKey(a, native16) | (shared ? 1ull << 34 : 0);
    const size_t upload_bytes = size_t(a.count) * (native16 ? 2u : 4u);
    const UINT bytes = UINT(upload_bytes);
    const auto ib_format = native16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    SnapshotIndices* snapshot = (!world_single_submission_ || shared) && !a.fenced && id && a.indices && a.count && chunk
        ? &L().snapshot_indices[KeptSlot(a.indices, id ^ a.count, format)] : nullptr;
    if (snapshot) {
        if (diag::Perf()) {
            ++L().snapshots.calls[0];
            if (!snapshot->id) ++L().snapshots.misses[0][0];
            else if (snapshot->id != id || snapshot->data != a.indices || snapshot->count != a.count || snapshot->format != format)
                ++L().snapshots.misses[0][1];
            else if (snapshot->epoch != epoch) ++L().snapshots.misses[0][2];
            else if (snapshot->chunk != chunk) ++L().snapshots.misses[0][3];
        }
        if (snapshot->id == id && snapshot->data == a.indices && snapshot->count == a.count &&
            snapshot->format == format && snapshot->epoch == epoch &&
            snapshot->chunk == chunk) {
            min = snapshot->min;
            max = snapshot->max;
            D3D12_INDEX_BUFFER_VIEW v{snapshot->gpu, bytes, ib_format};
            L().index_view = v;
            L().cl->IASetIndexBuffer(&v);
            if (diag::Perf()) { ++L().snapshots.hits[0]; L().snapshots.bytes[0] += upload_bytes; }
            return true;
        }
    }
    KeptIndices& kept = L().kept_indices[KeptSlot(a.indices, a.count, format)];
    bool same = kept.epoch == L().upload_epoch && kept.data == a.indices && kept.count == a.count &&
                kept.format == format;
    if (a.fenced && same) {
        min = kept.min;
        max = kept.max;
        D3D12_INDEX_BUFFER_VIEW v{kept.gpu, bytes, ib_format};
        L().index_view = v;
        L().cl->IASetIndexBuffer(&v);
        return true;
    }
    Alloc ib = Upload(upload_bytes, 4);
    auto* out = reinterpret_cast<uint32_t*>(ib.cpu);
    xenos::Endian e = xenos::Endian(a.index_endian);
    bool swap16 = e == xenos::Endian::Swap8In16;  // of the swaps only 8 in 16 stays within a 16 bit index
    IndexRange r;
    if (native16 && combined_renderer_ && a.snapshot && !a.fenced && !a.index32 &&
        a.index_min16 <= a.index_max16 && a.index_max16 != 0xFFFF) {
        r = {a.index_min16, a.index_max16};
        if (swap16) {
            // Keep the loop independent of DrawArgs so Clang can vectorize the swaps.
            const uint8_t* src = a.indices;
            auto* dst = reinterpret_cast<uint16_t*>(ib.cpu);
            const size_t count = a.count;
            for (size_t i = 0; i < count; ++i) {
                uint16_t v;
                std::memcpy(&v, src + i * 2, 2);
                dst[i] = __builtin_bswap16(v);
            }
        } else {
            std::memcpy(ib.cpu, a.indices, upload_bytes);
        }
    } else if (native16) r = CopyIndices16(a.indices, a.count, swap16, reinterpret_cast<uint16_t*>(ib.cpu));
    else if (a.index32) r = CopyIndices32(a.indices, a.count, e, out);
    else r = CopyIndices16(a.indices, a.count, swap16, out);
    if (auto& work = L().batch_copy; work.measure) {
        work.indices += upload_bytes;
        if (native16) work.narrow += upload_bytes;
    }
    if (auto* trace = L().lifetime_events) {
        trace->Write(ib.res, ib.offset, upload_bytes);
        trace->ReadRange(ib.res, ib.offset, upload_bytes);
    }
    if (diag::Perf()) {
        L().perf.copied[0] += upload_bytes;
        if (native16) {
            ++L().perf.strip16_uploads;
            L().perf.strip16_bytes += upload_bytes;
        }
    }
    if (r.min > r.max) return false;
    min = r.min;
    max = r.max;
    if (a.fenced) kept = {a.indices, a.count, format, L().upload_epoch, ib.gpu, min, max};
    if (snapshot && ib.res == chunk)
        *snapshot = {id, a.indices, a.count, format, epoch, ib.res, ib.gpu, min, max};
    D3D12_INDEX_BUFFER_VIEW v{ib.gpu, bytes, ib_format};
    L().index_view = v;
    L().cl->IASetIndexBuffer(&v);
    return true;
}

// indices into the upload ring as the host draws them: byte order fixed, fans, quads and loops made lists
bool D3D12Backend::UploadIndices(const DrawArgs& a, D3D12_PRIMITIVE_TOPOLOGY& topo, uint32_t& count, uint32_t& min,
                                 uint32_t& max, bool native16, bool mapped) {
    SampleUpload sample(L().uploads[0]);
    count = a.count;
    if (a.indices && DirectTopology(a.prim, topo)) return count && UploadDirectIndices(a, min, max, native16, mapped);
    // Sequential IDs through 0xfffe cannot include either of the original range scan's cut values.
    const bool sequential = !a.indices && a.start < 0xffff && a.count <= 0xffff - a.start;
    const bool complete_quads = a.prim == kPrimQuadList && (sequential || a.indices) &&
                                a.count && !(a.count % 4) && a.count / 4 <= UINT32_MAX / 24;
    auto bind = [&](const Alloc& ib, size_t bytes) {
        if (auto& work = L().batch_copy; work.measure) {
            work.indices += bytes;
            if (complete_quads) work.quads += bytes;
        }
        if (auto* trace = L().lifetime_events) {
            trace->Write(ib.res, ib.offset, bytes);
            trace->ReadRange(ib.res, ib.offset, bytes);
        }
        if (diag::Perf()) L().perf.copied[0] += bytes;
        D3D12_INDEX_BUFFER_VIEW v{ib.gpu, UINT(bytes), DXGI_FORMAT_R32_UINT};
        L().index_view = v;
        L().cl->IASetIndexBuffer(&v);
        return true;
    };
    std::vector<uint32_t>& src = L().index_src;
    // Every vertex of a complete quad occurs in its two triangles. Determine bounds before expansion.
    if (fast_quads_ && complete_quads) {
        topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        count = a.count / 4 * 6;
        if (sequential) {
            min = a.start;
            max = a.start + a.count - 1;
        } else {
            src.resize(a.count);
            const auto endian = xenos::Endian(a.index_endian);
            const auto range = a.index32 ? CopyIndices32(a.indices, a.count, endian, src.data()) :
                CopyIndices16(a.indices, a.count, endian == xenos::Endian::Swap8In16, src.data());
            min = !a.index32 && range.min == 0xFFFF ? UINT32_MAX : range.min;
            max = range.max;
            if (min > max) return false;
        }
        const size_t bytes = size_t(count) * 4;
        const Alloc ib = Upload(bytes, 4);
        for (uint32_t i = 0; i < a.count; i += 4) {
            const auto id = [&](uint32_t j) { return sequential ? a.start + j : src[j]; };
            const uint32_t triangles[] = {id(i), id(i + 1), id(i + 2), id(i), id(i + 2), id(i + 3)};
            std::memcpy(ib.cpu + (i / 4) * sizeof(triangles), triangles, sizeof(triangles));
        }
        return bind(ib, bytes);
    }
    src.resize(a.count);
    if (a.indices && a.index32) {
        std::memcpy(src.data(), a.indices, size_t(a.count) * 4);
        xenos::SwapEndian(reinterpret_cast<uint8_t*>(src.data()), size_t(a.count) * 4, xenos::Endian(a.index_endian));
    } else if (a.indices) {
        // of the swaps only 8 in 16 stays within a 16 bit index
        bool swap = xenos::Endian(a.index_endian) == xenos::Endian::Swap8In16;
        for (uint32_t i = 0; i < a.count; i++) {
            uint16_t v;
            std::memcpy(&v, a.indices + i * 2, 2);
            if (swap) v = __builtin_bswap16(v);
            src[i] = v == 0xFFFF ? 0xFFFFFFFF : v;  // strip cut as the host's 32 bit cut value
        }
    } else {
        for (uint32_t i = 0; i < a.count; i++) src[i] = a.start + i;
    }
    std::vector<uint32_t>& out = L().index_out;
    out.clear();
    switch (a.prim) {
        case kPrimPointList: topo = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; break;
        case kPrimLineList: topo = D3D_PRIMITIVE_TOPOLOGY_LINELIST; break;
        case kPrimLineStrip: topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; break;
        case kPrimTriangleStrip: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case kPrimLineLoop:
            topo = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
            if (!src.empty()) src.push_back(src[0]);
            break;
        case kPrimTriangleFan:
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 1; i + 1 < src.size(); i++) out.insert(out.end(), {src[0], src[i], src[i + 1]});
            break;
        case kPrimQuadList:
            topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 0; i + 3 < src.size(); i += 4) {
                out.insert(out.end(), {src[i], src[i + 1], src[i + 2], src[i], src[i + 2], src[i + 3]});
            }
            break;
        case kPrimTriangleList: topo = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        default:
            static bool logged = false;
            if (!std::exchange(logged, true)) LOGR("D3D12: primitive type %u left out", a.prim);
            return false;
    }
    const std::vector<uint32_t>& list = out.empty() ? src : out;
    count = uint32_t(list.size());
    if (!count) return false;
    min = UINT32_MAX;
    max = 0;
    for (uint32_t v : list) {
        if (v == 0xFFFF || v == 0xFFFFFFFF) continue;  // strip cuts
        min = std::min(min, v);
        max = std::max(max, v);
    }
    if (min > max) return false;
    Alloc ib = Upload(list.size() * 4, 4);
    std::memcpy(ib.cpu, list.data(), list.size() * 4);
    return bind(ib, list.size() * 4);
}

// the vertices the draw reads, copied raw into the upload ring; the vertex shader decodes them
D3D12_GPU_VIRTUAL_ADDRESS D3D12Backend::UploadStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min,
                                                      uint32_t max, bool native_restart) {
    SampleUpload sample(L().uploads[1]);
    L().stream_upload_valid = true;
    L().stream_upload_bytes = 0;
    const bool can_contain = use_contained_uploads_ && L().contained_uploads && !ext_ && !cap_ &&
        a.vertex_parent && a.snapshot && !a.fenced && !vs.unknown && !vs.memexport && a.count;
    bool checked_indices = false, clean_indices = false;
    auto indices_in_range = [&] {
        if (!checked_indices) {
            clean_indices = ContainedUploads::CleanIndices(a);
            checked_indices = true;
        }
        return clean_indices;
    };
    ParentUploadProbe::Lane* probe = L().parent_probe && !ext_ && !cap_ && !a.fenced && a.snapshot &&
        a.vertex_parent && !vs.unknown && !vs.memexport ? L().parent_probe : nullptr;
    if (probe) probe->Begin(a.vertex_parent, a.snapshot);
    ParentUploadProbe::Scope probe_scope{probe};
    auto* lane_upload = use_lane_vertex_ ? L().lane_uploads.get() : nullptr;
    if (lane_upload && (layered_recording_ || ext_ || cap_ || a.fenced || !a.snapshot || !a.vertex_parent ||
                        vs.unknown || vs.memexport || !a.count)) lane_upload = nullptr;
    auto known_indices = [&] {
        return native_restart || (a.indices ? (checked_indices && clean_indices) : ContainedUploads::CleanIndices(a));
    };
    std::vector<VertexFetchConstant>& fetch = L().stream_consts;
    // Each real entry is overwritten below. Only the fetchless binding needs a zero record.
    fetch.resize(std::max<size_t>(vs.fetches.size(), 1));
    if (vs.fetches.empty()) fetch[0] = {};
    auto& copied = L().stream_copies;  // stream and stride to ring offset of vertex 0
    copied.clear();
    for (size_t k = 0; k < vs.fetches.size(); k++) {
        const StreamFetch& sf = a.streams[k];
        VertexFetchConstant c = sf.fetch;
        c.format |= sf.endian << 8;
        uint32_t stride = std::max(c.stride, 4u);
        auto key = std::make_pair(sf.data, stride);
        auto it = std::find_if(copied.begin(), copied.end(), [&](const auto& c) { return c.first == key; });
        if (it == copied.end()) {
            // a fetch at an index the shader computed may read any vertex of its stream; the rest read the draw's
            bool anywhere = false;
            if (!vs.direct_fetches_only) {
                for (size_t j = 0; j < vs.fetches.size(); j++) {
                    if (vs.fetches[j].anywhere && a.streams[j].data == sf.data) {
                        anywhere = true;
                        break;
                    }
                }
            }
            int64_t low = anywhere ? 0 : std::max<int64_t>(int64_t(min) + a.base_vertex, 0);
            int64_t high = anywhere ? UINT32_MAX : std::max<int64_t>(int64_t(max) + a.base_vertex + 1, 0);
            uint64_t first = std::max<uint64_t>(uint64_t(low) * stride, sf.first);
            uint64_t end = std::min<uint64_t>(uint64_t(high) * stride, sf.size);
            uint64_t bytes = end > first ? end - first : 0;
            bool uploaded = false;
            // Empty/malformed ranges retain the original upload path but are not shared with other lanes.
            if (!sf.data || first > end || !bytes) L().stream_upload_valid = false;
            L().stream_upload_bytes += bytes;
            const uint8_t* from = sf.data + (first - sf.first);
            const uint8_t* tail = sf.data + (std::max(end, first) - sf.first);
            // Segmented children can reference the same immutable parent bytes. Key the actual subspan
            // so different stream origins cannot alias. Indices and whole-draw entries keep child identity.
            const uint64_t vertex_id = a.vertex_parent ? a.vertex_parent : a.snapshot;
            const uint8_t* vertex_data = a.vertex_parent ? from : sf.data;
            SnapshotVertices* snapshot = !a.fenced && a.snapshot && sf.data && bytes && L().vertex_chunk
                ? &L().snapshot_vertices[KeptSlot(vertex_data, vertex_id ^ first, end)] : nullptr;
            if (snapshot && diag::Perf()) {
                ++L().snapshots.calls[1];
                if (!snapshot->id) ++L().snapshots.misses[1][0];
                else if (snapshot->id != vertex_id || snapshot->data != vertex_data || snapshot->first != first || snapshot->end != end)
                    ++L().snapshots.misses[1][1];
                else if (snapshot->epoch != L().snapshot_storage_epoch) ++L().snapshots.misses[1][2];
                else if (snapshot->chunk != L().vertex_chunk) ++L().snapshots.misses[1][3];
            }
            KeptVertices& kept = anywhere ? L().kept_vertices[KeptSlot(tail, 0, 0)]
                                          : L().kept_vertices[KeptSlot(sf.data, first, end)];
            // Immutable snapshots never consult the fenced guest-memory table.
            bool range = a.fenced && (anywhere ? kept.tail == tail && kept.data <= from
                                  : !kept.tail && kept.data == sf.data && kept.first == first && kept.end == end);
            bool same = range && kept.epoch == L().upload_epoch;
            bool held = range && kept.chunk == L().vertex_chunk && kept.frame == frame_ && Unwritten(kept);
            ContainedUploads::Entry* enclosing = can_contain && !anywhere && bytes >= 4096 && sf.data && L().vertex_chunk
                ? &L().contained_uploads->Slot(vertex_id, uintptr_t(from), first, stride) : nullptr;
            uint64_t enclosing_offset = 0;
            auto reuse_lane_range = [&] {
                if (anywhere || !vs.straight_vertex_flow || !sf.data || !bytes || !known_indices()) return false;
                if (diag::Perf()) ++L().perf.lane_lookups;
                return lane_upload->Find(vertex_id, uintptr_t(from), first, end, stride, L().snapshot_storage_epoch,
                                         L().vertex_chunk, L().vertex_size, enclosing_offset) &&
                       ContainedUploads::FitsFetches(a, vs, sf, min, max, first, end, true);
            };
            if (snapshot && snapshot->id == vertex_id && snapshot->data == vertex_data &&
                snapshot->first == first && snapshot->end == end && snapshot->epoch == L().snapshot_storage_epoch &&
                snapshot->chunk == L().vertex_chunk) {
                copied.emplace_back(key, uint32_t(snapshot->offset - first));
                if (diag::Perf()) { ++L().snapshots.hits[1]; L().snapshots.bytes[1] += bytes; }
            } else if (enclosing && ContainedUploads::Offset(*enclosing, vertex_id, uintptr_t(from), first, end, stride,
                           L().snapshot_storage_epoch, L().vertex_chunk, L().vertex_size, enclosing_offset) &&
                       ContainedUploads::FitsFetches(a, vs, sf, min, max, first, end) && indices_in_range()) {
                // These guards describe this shader and draw. Other shaders must check their own fetches.
                copied.emplace_back(key, uint32_t(enclosing_offset - first));
                if (diag::Perf()) { ++L().perf.contained_hits; L().perf.contained_bytes += bytes; }
            } else if (a.fenced && (same || held)) {
                if (held) kept.rewrites = 0;
                // ring offset of this draw's first byte, less first
                uint64_t at = kept.offset + uint64_t(from - (anywhere ? kept.data : from));
                copied.emplace_back(key, uint32_t(at - first));
            } else if (lane_upload && reuse_lane_range()) {
                copied.emplace_back(key, uint32_t(enclosing_offset - first));
                if (diag::Perf()) { ++L().perf.lane_hits; L().perf.lane_saved += bytes; }
            } else {
                Alloc v = Upload(std::max<uint64_t>(bytes, 16), 16);
                if (v.res != L().vertex_chunk) {
                    L().stream_upload_valid = false;
                    static bool logged = false;
                    if (!std::exchange(logged, true)) LOGR("D3D12: vertex data past its upload chunk reads as zero");
                } else if (a.fenced) {
                    uint32_t rewrites = range ? kept.rewrites : 0;
                    kept = {anywhere ? from : sf.data, first, end, L().upload_epoch, v.offset, anywhere ? tail : nullptr,
                            v.res, frame_};
                    kept.rewrites = rewrites;
                    if (anywhere && bytes >= kWatchedStream && rewrites < kRewritesWatched) WatchKept(kept, from, bytes);
                }
                uint64_t omitted = 0;
                bool copied_by_trial = false;
                if (L().sparse_writes && !k && !ext_ && !cap_ && !layered_recording_ && L().stream_upload_valid &&
                    v.res == L().vertex_chunk && L().vertex_chunk && L().vertex_size <= UINT32_MAX &&
                    v.offset <= L().vertex_size && bytes <= L().vertex_size - v.offset) {
                    const auto& ring = LaneRing();
                    if (ring.list[ring.at].mapped_for_read)
                        copied_by_trial = L().sparse_writes->Copy(a, vs, min, max, first, end, native_restart,
                                v.offset, v.cpu, from, omitted, L().sparse_observers, v.res);
                }
                if (bytes && !copied_by_trial) {
                    if (L().count_shadow) L().shadow.written += bytes;
                    auto& work = L().batch_copy;
                    if (work.measure) work.written += bytes;
                    // Only owned, immutable city-sized streams. Do not defer mutable guest pointers,
                    // unbounded fetches, or an allocation beyond this draw's bound upload chunk.
                    if ((work.queue || work.measure) && bytes >= 128 * 1024 && stride == 28 &&
                        a.snapshot && a.vertex_parent && !a.fenced && !anywhere && !vs.unknown &&
                        !vs.memexport && L().stream_upload_valid && v.res && v.res == L().vertex_chunk &&
                        v.offset <= L().vertex_size && bytes <= L().vertex_size - v.offset) {
                        if (work.measure) work.eligible += bytes;
                        if (work.queue) copied_by_trial = work.queue->Offer(v.cpu, from, size_t(bytes));
                    }
                    if (!copied_by_trial) std::memcpy(v.cpu, from, size_t(bytes));
                }
                if (auto* trace = L().lifetime_events; trace && bytes) {
                    const bool candidate = !OnRenderThread() && !k && !ext_ && !cap_ && !layered_recording_ &&
                        L().stream_upload_valid && v.res && v.res == L().vertex_chunk && L().vertex_size <= UINT32_MAX &&
                        v.offset <= L().vertex_size && bytes <= L().vertex_size - v.offset &&
                        SparseUploadProbe::Eligible(a, vs, min, max, first, end, native_restart);
                    if (candidate) {
                        trace->ConditionalWrite(v.res, v.offset, bytes);
                        if (lifetime_->births) trace->Holes(v.res, a, vs, min, max, first, end, native_restart, v.offset);
                    } else if (!copied_by_trial) trace->Write(v.res, v.offset, bytes);
                    else trace->Invalidate();
                }
                uploaded = bytes != 0;
                if (diag::Perf()) {
                    auto& perf = L().perf;
                    perf.copied[1] += bytes - omitted;
                    if (anywhere && bytes) {
                        perf.anywhere_bytes += bytes;
                        auto& c = perf.computed;
                        if (a.fenced) c.fenced += bytes;
                        else if (a.snapshot && a.vertex_parent) c.parent += bytes;
                        else if (a.snapshot) c.snapshot += bytes;
                        else c.other += bytes;
                        c.largest = std::max(c.largest, bytes);
                    }
                }
                if (snapshot && v.res == L().vertex_chunk)
                    *snapshot = {vertex_id, vertex_data, first, end, L().snapshot_storage_epoch, v.res, v.offset};
                if (lane_upload && bytes && v.res == L().vertex_chunk)
                    lane_upload->Copied({vertex_id, L().snapshot_storage_epoch, uintptr_t(from), first, end, v.offset,
                                         v.res, stride}, L().vertex_size);
                if (enclosing && v.res == L().vertex_chunk && v.offset <= L().vertex_size && bytes <= L().vertex_size - v.offset)
                    *enclosing = {vertex_id, L().snapshot_storage_epoch, uintptr_t(from), first, end, v.offset, v.res, stride};
                copied.emplace_back(key, uint32_t(v.offset - first));
            }
            it = copied.end() - 1;
            const uint64_t offset = uint32_t(it->second + uint32_t(first));
            if (offset > L().vertex_size || bytes > L().vertex_size - offset) L().stream_upload_valid = false;
            if (L().sparse_probe && !k && !ext_ && !cap_ && !layered_recording_ &&
                L().stream_upload_valid && L().vertex_chunk && L().vertex_size <= UINT32_MAX) {
                L().sparse_probe->Observe(a, vs, min, max, first, end, native_restart, offset, uploaded);
            }
            if (probe) {
                auto* range = probe->Add(reinterpret_cast<uintptr_t>(from), first, end, stride,
                    reinterpret_cast<uintptr_t>(L().vertex_chunk), L().vertex_size, offset, uploaded, L().snapshot_storage_epoch);
                if (range && probe->EarlierAllocation(*range)) {
                    // Metadata only: an index scan belongs to the existing reuse path, never to this diagnostic.
                    range->fetch_safe = !layered_recording_ && vs.straight_vertex_flow && !anywhere && a.count &&
                        ContainedUploads::FitsFetches(a, vs, sf, min, max, first, end, true) &&
                        known_indices();
                }
            }
        }
        c.address += it->second;
        fetch[k] = c;
    }
    probe_scope.End(L().stream_upload_valid);
    if (lane_upload) lane_upload->EndDraw(L().stream_upload_valid);
    return HeldConstants(kRootFetch, fetch.data(), uint32_t(fetch.size() * sizeof(VertexFetchConstant)));
}

// float constants come big endian from the title's banks: swapped as they go up, skipped when unchanged
void D3D12Backend::BindConstants(const State& s, D3D12_GPU_VIRTUAL_ADDRESS fetch, DrawConstants& c, const Target* rt,
                                 uint32_t src_blend, const DrawUpload* tile) {
    SampleUpload sample(L().uploads[2]);
    auto bind = [&](uint32_t root, const uint8_t* be, uint32_t bytes) {
        if (!L().const_gpu[root] || std::memcmp(L().const_last[root], be, bytes) != 0) {
            Alloc a = Upload(bytes, kCbAlign);
            for (uint32_t i = 0; i < bytes; i += 4) {
                uint32_t v = Be32(be + i);
                std::memcpy(a.cpu + i, &v, 4);
            }
            std::memcpy(L().const_last[root], be, bytes);
            if (auto* trace = L().lifetime_events) {
                trace->Write(a.res, a.offset, bytes);
                trace->ReadRange(a.res, a.offset, bytes);
            }
            L().const_gpu[root] = a.gpu;
            L().const_held[root][0] = L().const_held[root][1] = ~0ull;
        }
        D3D12_GPU_VIRTUAL_ADDRESS gpu = L().const_gpu[root];
        if (Latch(L().binds.roots[root], gpu)) L().cl->SetGraphicsRootConstantBufferView(root, gpu);
    };
    if (ext_) {
        L().replayed[0] = L().replayed[1] = {};
        float vsc[256][4];
        for (uint32_t i = 0; i < kConstBytes; i += 4) {
            uint32_t v = Be32(s.consts + i);
            std::memcpy(reinterpret_cast<uint8_t*>(vsc) + i, &v, 4);
        }
        ext_->Constants(vsc, c.ext, rt, src_blend);
        // back to the title's byte order, so one upload path serves both
        uint8_t be[kConstBytes];
        for (uint32_t i = 0; i < kConstBytes; i += 4) {
            uint32_t v;
            std::memcpy(&v, reinterpret_cast<uint8_t*>(vsc) + i, 4);
            v = __builtin_bswap32(v);
            std::memcpy(be + i, &v, 4);
        }
        bind(kRootVsConsts, be, kConstBytes);
        bind(kRootPsConsts, s.consts + kConstBytes, kConstBytes);
    } else {
        static const uint64_t kNone[2] = {};
        auto replay = [&](uint32_t root, const Shader* shader) {
            if (!tile || !shader || !combined_renderer_ || tile->generation != draw_upload_generation_ ||
                tile->floats[root].shader != shader || L().lifetime_events || layered_recording_) return TileFloats{};
            return tile->floats[root];
        };
        BindFloats(kRootVsConsts, s.consts, s.vs->info.constants, replay(kRootVsConsts, s.vs));
        BindFloats(kRootPsConsts, s.consts + kConstBytes, s.ps ? s.ps->info.constants : kNone, replay(kRootPsConsts, s.ps));
    }
    uint8_t flow[sizeof(FlowConstants)];
    std::memcpy(flow, s.bools, 32);
    std::memcpy(flow + 32, s.loops, 128);
    bind(kRootFlow, flow, sizeof(flow));
    D3D12_GPU_VIRTUAL_ADDRESS draw = HeldConstants(kRootDraw, &c, sizeof(c));
    if (Latch(L().binds.roots[kRootDraw], draw)) L().cl->SetGraphicsRootConstantBufferView(kRootDraw, draw);
    if (Latch(L().binds.roots[kRootFetch], fetch)) L().cl->SetGraphicsRootConstantBufferView(kRootFetch, fetch);
}

// a stage's float constants: only the blocks its shader reads are compared and swapped into the ring; an upload is
// kept while it holds every block a draw reads
void D3D12Backend::BindFloats(uint32_t root, const uint8_t* be, const uint64_t (&read)[2], TileFloats replay) {
    constexpr uint32_t kBlock = 32;  // two constants, a bit of read
    uint64_t(&held)[2] = L().const_held[root];
    bool same = L().const_gpu[root] && !(read[0] & ~held[0]) && !(read[1] & ~held[1]);
    // A repeated first-tile address and identical read mask prove equality to the previous local shadow.
    // Preserve every ordinary allocation and write on changes since the raw vertex view aliases this ring.
    const auto prior = std::exchange(L().replayed[root], replay);
    const bool proven = replay.gpu && (replay.gpu == L().const_gpu[root] ||
        (replay.gpu == prior.gpu && replay.shader == prior.shader));
    for (uint32_t w = 0; w < 2 && same && !proven; w++) {
        if (read[w] == ~0ull) {
            same = std::memcmp(L().const_last[root] + w * 64 * kBlock, be + w * 64 * kBlock, 64 * kBlock) == 0;
            continue;
        }
        for (uint64_t m = read[w]; m && same; m &= m - 1) {
            uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
            same = std::memcmp(L().const_last[root] + at, be + at, kBlock) == 0;
        }
    }
    if (!same) {
        // the view's base is constant 0 and must lie inside the buffer: room up to the last block read, only the read
        // blocks written
        const uint32_t end = FloatUploadBytes(read);
        Alloc a = Upload(end, kCbAlign);
        // A sparse float-constant upload does not initialize its gaps. Conservatively allow
        // the entire allocated constant range to be read without ever crediting it as a write.
        if (auto* trace = L().lifetime_events) trace->ReadRange(a.res, a.offset, end);
        if (read[0] == ~0ull && read[1] == ~0ull) {
            // Relative addressing reads the entire bank; convert the contiguous range in one pass.
            for (uint32_t i = 0; i < kConstBytes; i += 4) {
                uint32_t v = Be32(be + i);
                std::memcpy(a.cpu + i, &v, 4);
            }
            std::memcpy(L().const_last[root], be, kConstBytes);
        } else {
            for (uint32_t w = 0; w < 2; w++) {
                for (uint64_t m = read[w]; m; m &= m - 1) {
                    uint32_t at = (w * 64 + uint32_t(std::countr_zero(m))) * kBlock;
                    // Read each marked pair once. Keep the original bytes for the
                    // next comparison and swap the local block as a vector.
                    uint32_t words[kBlock / sizeof(uint32_t)];
                    std::memcpy(words, be + at, kBlock);
                    std::memcpy(L().const_last[root] + at, words, kBlock);
                    for (auto& word : words) word = __builtin_bswap32(word);
                    std::memcpy(a.cpu + at, words, kBlock);
                }
            }
        }
        held[0] = read[0];
        held[1] = read[1];
        L().const_gpu[root] = a.gpu;
    }
    D3D12_GPU_VIRTUAL_ADDRESS gpu = replay.gpu ? replay.gpu : L().const_gpu[root];
    if (Latch(L().binds.roots[root], gpu)) L().cl->SetGraphicsRootConstantBufferView(root, gpu);
}

// One immutable bounded descriptor per cached raw resource, independent of texture-table changes.
// BindViews reserves room before choosing the resource; this allocation must not submit or recycle it.
uint32_t D3D12Backend::BindVertexTable(ID3D12Resource* resource, uint64_t bytes) {
    const size_t slot = ((uintptr_t(resource) >> 4) ^ (bytes >> 4)) % kRawVertexTables;
    RawVertexTable& held = L().raw_tables[slot];
    if (held.resource && held.resource == resource && held.bytes == bytes) return held.table;
    const uint32_t table = AllocViews(1);
    if (diag::Perf()) ++L().perf.table_allocations[2];
    D3D12_SHADER_RESOURCE_VIEW_DESC raw = RawView(bytes);
    dev_->CreateShaderResourceView(resource, &raw, ViewCpu(table));
    held = {resource, bytes, table};
    return table;
}

// the texture tables of both stages and the vertex bytes; first, as running out of descriptors submits the list
void D3D12Backend::BindViews(const State& s, const ShaderInfo& vs, const ShaderInfo& ps, const DrawUpload* reuse,
                             const TextureWords* words, bool defer_vertices) {
    uint32_t* vs_samplers = L().draw_samplers[0];
    uint32_t* ps_samplers = L().draw_samplers[1];
    uint32_t vs_views, ps_views;
    for (;;) {
        const uint32_t used = L().views[frame_ % kFrames];
        if (OnRenderThread() && (used > L().view_count || kDrawViews > L().view_count - used)) Submit(true);
        const uint64_t generation = draw_upload_generation_;
        const uint32_t heap = sampler_switches_;
        bool fresh = false, ps_made = false;
        vs_views = BindTextures(s, vs, ShaderStage::Vertex, 0, kVsTextures, vs_samplers, fresh, words);
        ps_views = BindTextures(s, ps, ShaderStage::Pixel, 0, kPsTextures, ps_samplers, ps_made,
                                words && s.ps ? words + 1 : nullptr);
        if (generation == draw_upload_generation_ && heap == sampler_switches_) break;
        // A switch can occur partway through either stage's samplers, with or without a physical recycle.
        // Discard both partial tables/indices and retry before selecting the raw chunk or binding any handle.
        Unbind();
    }
    const UploadChunks& ring = LaneRing();
    const UploadChunk& chunk = ring.list[ring.at];
    L().vertex_chunk = reuse ? reuse->vertices : chunk.res.Get();
    L().vertex_size = reuse ? reuse->vertex_size : chunk.size;
    if (L().sparse_observers) L().sparse_observers->Bind(L().vertex_chunk, vs, ext_ || cap_ || layered_recording_);
    if (L().lifetime_events && lifetime_->births && (ext_ || cap_ || layered_recording_ || vs.unknown ||
        vs.memexport || vs.fetch_anywhere || (!vs.fetches.empty() && !vs.straight_vertex_flow) ||
        std::any_of(vs.fetches.begin(), vs.fetches.end(), [](const auto& f) { return f.anywhere; })))
        L().lifetime_events->UnboundedBind(L().vertex_chunk);
    if (!defer_vertices) BindRawVertices();
    if (Latch(L().binds.roots[kRootVsViews], ViewGuest(vs_views).ptr)) {
        L().cl->SetGraphicsRootDescriptorTable(kRootVsViews, ViewGuest(vs_views));
    }
    if (Latch(L().binds.roots[kRootPsViews], ViewGuest(ps_views).ptr)) {
        L().cl->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(ps_views));
    }
}

void D3D12Backend::BindRawVertices() {
    const uint32_t vertices = BindVertexTable(L().vertex_chunk, L().vertex_size);
    if (Latch(L().binds.roots[kRootVertices], ViewGuest(vertices).ptr))
        L().cl->SetGraphicsRootDescriptorTable(kRootVertices, ViewGuest(vertices));
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(D3D12_PRIMITIVE_TOPOLOGY topo) {
    if (topo == D3D_PRIMITIVE_TOPOLOGY_POINTLIST) return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    if (topo == D3D_PRIMITIVE_TOPOLOGY_LINELIST || topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP) {
        return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
    }
    return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
}

// Batches: the draws of a run of recorded commands split over the lanes, each recording its share into its own
// command list. Prepare first does on the render thread's list everything they would change in what they share

std::vector<std::unique_ptr<D3D12Backend::Lane>> D3D12Backend::MakeLanes() {
    std::vector<std::unique_ptr<Lane>> lanes;
    for (uint32_t i = 0; i < kLanes; i++) {
        lanes.push_back(std::make_unique<Lane>());
        if (i) {
            lanes.back()->view_base = kRenderLaneViews + (i - 1) * kBatchLaneViews;
            lanes.back()->view_count = kBatchLaneViews;
            lanes.back()->chunk_size = kLaneChunk;
        }
    }
    return lanes;
}

thread_local D3D12Backend::Lane* D3D12Backend::t_lane_ = nullptr;

// a frame's lane rings, descriptors and allocators, once the GPU is past them
void D3D12Backend::RecycleLanes() {
    InvalidateDrawUploads();
    if (lifetime_) ++lifetime_->retirements;
    if (sparse_survey_) sparse_survey_->FinishObserverSegment();
    uint32_t f = uint32_t(frame_ % kFrames);
    for (auto& lane : lanes_) {
        lane->raw_tables = {};  // before descriptor offsets/resources can be reused
        // Same completed fence as the command allocators and raw SRV descriptors.
        if (city_pool_.Count()) lane->city_pins[f] = {};
        if (lifetime_) {
            for (const auto& chunk : lane->rings[f].list) if (chunk.res) lifetime_->tracker.BeginRetired(chunk.res.Get());
        }
        Recycle(lane->rings[f], lifetime_ ? &lifetime_->tracker : nullptr);
        lane->views[f] = 0;
        lane->upload_epoch++;
        lane->snapshot_storage_epoch++;
        if (diag::Perf()) ++lane->perf.recycles;
        if (lane->allocs[f]) lane->allocs[f]->Reset();
    }
}

// a batch draw's targets made, cleared and drawable, its textures uploaded and readable, its samplers made
void D3D12Backend::Prepare(const State& s) {
    if (!s.vs || !s.consts || !s.fetch) return;
    static const ShaderInfo kNoPixelShader;
    // surface, colour and depth infos, then what else picks and sizes the targets
    constexpr uint32_t kTargetInfos = 6;
    std::array<uint32_t, 12> regs;
    for (uint32_t i = 0; i < kTargetInfos; i++) regs[i] = s.Reg(kRbSurfaceInfo + i);
    regs[6] = s.Reg(kPaScWindowScissorBr);
    regs[7] = s.Reg(kRbColorMask);
    regs[8] = s.Reg(kRbDepthControl);
    regs[9] = s.ps ? s.ps->info.exports : 0;
    regs[10] = std::bit_cast<uint32_t>(ShadowScale(s));
    regs[11] = NativeColor(s);
    // the draw before readied the same targets
    if (!targets_prepared_ || regs != prepared_targets_) {
        PipelineKey k;
        Bound b;
        BindTargets(s, s.ps ? s.ps->info : kNoPixelShader, k, b);
        prepared_targets_ = regs;
        targets_prepared_ = true;
    }
    PrepareTextures(s, s.vs->info, ShaderStage::Vertex, kVsTextures);
    if (s.ps) PrepareTextures(s, s.ps->info, ShaderStage::Pixel, kPsTextures);
}

void D3D12Backend::PrepareTextures(const State& s, const ShaderInfo& info, ShaderStage stage, uint32_t slots) {
    const auto material = MaterialTextures(s, stage == ShaderStage::Pixel, texture_sharpness_);
    uint32_t used = std::min<uint32_t>(uint32_t(info.textures.size()), slots);
    for (uint32_t i = 0; i < used; i++) {
        const TextureBinding& b = info.textures[i];
        uint32_t fetch[6];
        ReadFetch(s, b.fetch, fetch);
        PreparedSlot& p = prepared_[stage == ShaderStage::Vertex ? 0 : 1][i];
        bool same_fetch = std::memcmp(p.fetch, fetch, sizeof(fetch)) == 0;
        const int sharpness = material.For(b.fetch);
        if (p.binding == &b && p.heap == sampler_switches_ && p.sharpness == sharpness && same_fetch) {
            if (p.res) Transition(p.res, *p.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            continue;
        }
        PreparedKey key;
        std::copy(fetch, fetch + 6, key.fetch);
        key.binding = &b;
        key.sharpness = sharpness;
        key.slot = (stage == ShaderStage::Vertex ? 0 : kPsTextures) + i;
        bool added = false;
        PreparedEntry* seen = FindPrepared(key, added);
        if (seen && !added && seen->slot.heap == sampler_switches_) {
            p = seen->slot;
            if (p.res) Transition(p.res, *p.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
            continue;
        }
        xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
        ID3D12Resource* res = nullptr;
        bool authored_mips = false;
        D3D12_RESOURCE_STATES* state = nullptr;
        if (Resolved* r = FindResolved(t, b, stage, i)) {
            res = r->res.Get();
            state = &r->state;
        } else if (Texture* tex = FrameTexture(fetch, t)) {
            if (tex->swap) tex = tex->swap;
            authored_mips = tex->levels > 1;
            res = tex->res.Get();
            state = &tex->state;
        }
        if (res) Transition(res, *state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        D3D12_SAMPLER_DESC d = SamplerDesc(b, fetch, t, authored_mips ? sharpness : 0);
        SamplerRun(&d, 1);
        p.binding = &b;
        p.sharpness = sharpness;
        std::copy(fetch, fetch + 6, p.fetch);
        p.heap = sampler_switches_;
        p.res = res;
        p.state = state;
        if (seen) seen->slot = p;
    }
}

// the batch's entry for k, emptied for it when new; null once the table is full
D3D12Backend::PreparedEntry* D3D12Backend::FindPrepared(const PreparedKey& k, bool& added, bool insert) {
    constexpr size_t kMask = kPreparedEntries - 1;
    uint64_t h = reinterpret_cast<uintptr_t>(k.binding) ^ k.slot;
    for (uint32_t f : k.fetch) h = (h ^ f) * 0x9E3779B97F4A7C15ull;
    size_t at = size_t(h ^ (h >> 29)) & kMask;
    for (size_t probe = 0; probe < kPreparedEntries; probe++, at = (at + 1) & kMask) {
        PreparedEntry& e = prepared_batch_[at];
        if (e.generation != prepared_generation_) {
            if (!insert) return nullptr;
            e = {k, {}, prepared_generation_};
            added = true;
            return &e;
        }
        if (e.key == k) {
            added = false;
            return &e;
        }
    }
    return nullptr;
}

void D3D12Backend::ClearPrepared() {
    if (++prepared_generation_ != 0) return;
    for (PreparedEntry& e : prepared_batch_) e.generation = 0;
    prepared_generation_ = 1;
}

bool D3D12Backend::TargetsReadyForAppend(const State& s) const {
    if (!targets_prepared_ || !s.vs || !s.consts || !s.fetch) return false;
    const uint32_t width = TargetWidth(s), height = TargetHeight(s);
    auto ready = [&](uint32_t info, bool depth, bool scale_override) {
        const Surface sf{Bits(info, 0, 12), depth ? Bits(info, 16, 1) : EdramColorFormat(Bits(info, 16, 4)),
                         SurfaceSamples(s), SurfacePitch(s)};
        const auto it = targets_.find(TargetMapKey(sf, depth, width, 0, scale_override));
        return it != targets_.end() && it->second.res && it->second.height >= height &&
               it->second.state == (depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET) &&
               !span_clears_.contains(&it->second);
    };
    for (uint32_t i = 0; s.ps && i < 4; ++i)
        if ((s.ps->info.exports & (1u << i)) && Bits(s.Reg(kRbColorMask), i * 4, 4) &&
            !ready(ColorInfo(s, i), false, i == 0 && NativeColor(s)))
            return false;
    return !Bits(s.Reg(kRbDepthControl), 0, 3) || ready(s.Reg(kRbDepthInfo), true, ShadowScale(s) != 0);
}

// A later group can share this dispatch only when its preparation would issue no GPU work.
// Only accept the same active attachments, with no change in size or sample count. Existing
// texture resources must already be readable and their samplers present on the current heap.
bool D3D12Backend::PreparedForAppend(const State& last, const State& next) {
    if (!targets_prepared_ || !last.vs || !last.consts || !last.fetch ||
        !next.vs || !next.consts || !next.fetch || next.Reg(kRbSurfaceInfo) != last.Reg(kRbSurfaceInfo) ||
        TargetWidth(next) != TargetWidth(last) || TargetHeight(next) != TargetHeight(last) ||
        NativeColor(next) != NativeColor(last)) return false;
    const uint32_t last_colors = last.ps ? last.ps->info.exports : 0;
    const uint32_t next_colors = next.ps ? next.ps->info.exports : 0;
    for (uint32_t i = 0; i < 4; ++i) {
        const bool old_active = (last_colors & (1u << i)) && Bits(last.Reg(kRbColorMask), i * 4, 4);
        const bool new_active = (next_colors & (1u << i)) && Bits(next.Reg(kRbColorMask), i * 4, 4);
        if (old_active != new_active || (new_active && ColorInfo(next, i) != ColorInfo(last, i))) return false;
    }
    const bool depth = Bits(next.Reg(kRbDepthControl), 0, 3) != 0;
    if (depth != (Bits(last.Reg(kRbDepthControl), 0, 3) != 0) ||
        (depth && (next.Reg(kRbDepthInfo) != last.Reg(kRbDepthInfo) ||
                   (shadow_side_ && ShadowScale(next) != ShadowScale(last))))) return false;

    auto ready = [&](const ShaderInfo& info, ShaderStage stage, uint32_t slots) {
        const auto material = MaterialTextures(next, stage == ShaderStage::Pixel, texture_sharpness_);
        const size_t used = std::min<size_t>(slots, info.textures.size());
        for (uint32_t i = 0; i < used; ++i) {
            const TextureBinding& binding = info.textures[i];
            PreparedKey key;
            key.binding = &binding;
            key.sharpness = material.For(binding.fetch);
            key.slot = (stage == ShaderStage::Vertex ? 0 : kPsTextures) + i;
            ReadFetch(next, binding.fetch, key.fetch);
            const auto t = xenos::DecodeTextureFetch(key.fetch);
            // Building a stacked resolve may copy multiple slices and transition their sources.
            if (t.stacked_layers > 1) return false;
            bool added = false;
            PreparedEntry* entry = FindPrepared(key, added, false);
            if (entry && entry->slot.heap == sampler_switches_ && entry->slot.res &&
                *entry->slot.state == D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE) continue;
            ID3D12Resource* resource = nullptr;
            bool authored_mips = false;
            D3D12_RESOURCE_STATES* state = nullptr;
            if (Resolved* r = FindResolved(t, binding, stage, i)) {
                resource = r->res.Get();
                state = &r->state;
            } else {
                std::array<uint32_t, 6> fetch;
                std::copy_n(key.fetch, fetch.size(), fetch.begin());
                const auto found = frame_textures_.find(fetch);
                if (found == frame_textures_.end() || !found->second) return false;
                Texture* texture = found->second->swap ? found->second->swap : found->second;
                authored_mips = texture->levels > 1;
                resource = texture->res.Get();
                state = &texture->state;
            }
            if (!resource || *state != D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE) return false;
            const auto desc = SamplerDesc(binding, key.fetch, t, authored_mips ? key.sharpness : 0);
            if (!sampler_sets_.contains(Hash64(&desc, sizeof(desc), 1))) return false;
            // Memoize a successful read-only lookup. No commands, resources or descriptors were created.
            if (!entry) entry = FindPrepared(key, added);
            if (entry) {
                entry->slot.binding = &binding;
                entry->slot.sharpness = key.sharpness;
                std::copy_n(key.fetch, 6, entry->slot.fetch);
                entry->slot.heap = sampler_switches_;
                entry->slot.res = resource;
                entry->slot.state = state;
            }
        }
        return true;
    };
    return ready(next.vs->info, ShaderStage::Vertex, kVsTextures) &&
           (!next.ps || ready(next.ps->info, ShaderStage::Pixel, kPsTextures));
}

// on a pool thread: draws first to end of batch_ into the lane's own list
void D3D12Backend::RecordLane(Lane& lane, size_t first, size_t end, const DrawFinish& finish,
                              UINT begin_mark, UINT end_mark) {
    t_lane_ = &lane;
    // Recycled bytes were last written by an earlier joined batch. Order this worker's WC streaming reads.
    if (lane.sparse_writes) std::atomic_thread_fence(std::memory_order_seq_cst);
    lane.pending_upload_count = 0;
    if (use_lane_vertex_ && lane.lane_uploads) lane.lane_uploads->BeginBatch();
    const bool measure = diag::Perf();
    const auto start = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    lane.cl->Reset(lane.allocs[frame_ % kFrames].Get(), nullptr);
    Rebind();
    if (lane.unbinds != unbinds_) Unbind();
    lane.unbinds = unbinds_;
    batch_timing_.Mark(lane.cl.Get(), begin_mark);
    for (size_t i = first; i < end; i++) {
        if (finish) finish(i);
        Draw(*batch_[i].first, *batch_[i].second);
    }
    batch_timing_.Mark(lane.cl.Get(), end_mark);
    lane.cl->Close();
    if (measure) {
        ++lane.perf.jobs;
        lane.perf.draws += end - first;
        lane.perf.record_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    }
    t_lane_ = nullptr;
}

void D3D12Backend::DrawBatch(size_t count, const DrawSource& get, const DrawFinish& finish) {
    RecordDrawGroup(count, count, get, finish);
}

void D3D12Backend::DrawBatchAhead(size_t count, const DrawSource& get, const std::function<void()>& prepare_next) {
    RecordDrawGroup(count, count, get, {}, prepare_next);
}

void D3D12Backend::DrawAdjacentTileGroups(size_t first, size_t count, const DrawSource& get) {
    if (!BatchesAdjacentTiles() || count - first < 2 * kLaneDraws) {
        Backend::DrawAdjacentTileGroups(first, count, get);
        return;
    }
    if (!DrawViewsFit(count, std::min<size_t>(kLanes - 1, count / kLaneDraws))) {
        if (diag::Perf()) ++g_perf.descriptor_fallbacks;
        Backend::DrawAdjacentTileGroups(first, count, get);
        return;
    }
    // Consume the visitor exactly once. A rejected tail is replayed from these owned state pointers.
    tiled_entries_.resize(count);
    for (size_t i = 0; i < count; ++i) get(i, tiled_entries_[i].first, tiled_entries_[i].second);
    auto read = [&](size_t i, const State*& s, const DrawArgs*& a) {
        s = tiled_entries_[i].first;
        a = tiled_entries_[i].second;
    };
    const size_t recorded = RecordDrawGroup(first, count, read, {});
    if (recorded < count)
        DrawBatch(count - recorded, [&](size_t i, const State*& s, const DrawArgs*& a) { read(recorded + i, s, a); }, {});
}

size_t D3D12Backend::RecordDrawGroup(size_t first, size_t count, const DrawSource& get, const DrawFinish& finish,
                                     const std::function<void()>& prepare_next) {
    hitch::Timer group{hitch::Record};
    const bool measure = diag::Perf();
    size_t lanes = std::min<size_t>(kLanes - 1, count / kLaneDraws);
    // Resource-specific vertex tables can use more descriptors than lane-local uploads. Reserve the entire
    // batch's worst case before launching workers: never wrap a live worker slice after an earlier cache hit.
    // The existing serial path safely submits/waits if its own descriptors fill; draw order is unchanged.
    const bool views_fit = lanes < 2 || DrawViewsFit(count, lanes);
    if (lanes < 2 || !BatchesDraws() || !views_fit) {
        if (measure) {
            if (!views_fit) { ++g_perf.upload_serial_batches; g_perf.upload_serial_draws += count; }
            if (lanes < 2) {
                ++g_perf.small_batches;
                g_perf.small_draws += count;
            } else {
                ++g_perf.disabled_batches;
                g_perf.disabled_draws += count;
            }
        }
        auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Draw, count);
        Backend::DrawBatch(count, get, finish);
        if (prepare_next) prepare_next();
        return count;
    }
    const auto start = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const uint64_t trace_start = measure_copies_ && submissions_ ? BatchStamp() : 0;
    batch_.resize(count);
    // textures and resolves may have changed since the last batch
    for (auto& stage : prepared_) std::fill(std::begin(stage), std::end(stage), PreparedSlot{});
    targets_prepared_ = false;
    ClearPrepared();
    {
        auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Prepare, first);
        for (size_t i = 0; i < first; i++) {
            get(i, batch_[i].first, batch_[i].second);
            // Shared geometry is texture-free, its array attachments have already been transitioned, and
            // each admitted pipeline was prepared before recording. Preparing ordinary EDRAM here would
            // both waste time and mutate target state before we know the shared prefix succeeded.
            if (!layered_recording_) Prepare(*batch_[i].first);
        }
        if (first < count) {
            const State& last = *batch_[first - 1].first;
            const bool targets_ready = TargetsReadyForAppend(last);
            // Recheck the final resources/heaps after every preparation in the first group has finished.
            // Successful lookups from this point remain valid through this read-only scan.
            ClearPrepared();
            for (size_t i = first; i < count; ++i) {
                get(i, batch_[i].first, batch_[i].second);
                if (targets_ready && PreparedForAppend(last, *batch_[i].first)) continue;
                // A later upload, transition or attachment change stays behind the original group's draws.
                count = first;
                lanes = std::min<size_t>(kLanes - 1, count / kLaneDraws);
                if (measure) ++g_perf.prepare_fallbacks;
                break;
            }
            if (measure && first < count) ++g_perf.joined_groups;
        }
    }
    std::array<size_t, kLanes + 1> cuts{};
    for (size_t i = 0; i <= lanes; ++i) cuts[i] = i * count / lanes;
    const bool ordinary = !cap_ && !ext_ && !layered_recording_ && !finish;
    const bool track = measure_copies_ && ordinary;
    const auto began = track ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool try_upload_cuts = upload_cuts_ && ordinary && first == count && count == kBalancedDraws;
    bool recut = false;
    if (batch_balance_ || try_upload_cuts) {
        // A finish callback may still populate draw metadata on its worker. Keep that contract untouched.
        if (!finish && count <= kBalancedDraws) {
            std::array<size_t, kLanes + 1> candidate{};
            const auto output = std::span(candidate.data(), lanes + 1);
            bool fits;
            if (try_upload_cuts) {
                fits = UploadDrawCuts(std::span(batch_.data(), count), std::span(cuts.data(), lanes + 1), output);
            } else {
                std::array<uint64_t, kBalancedDraws> costs;
                for (size_t i = 0; i < count; ++i) costs[i] = BatchDrawCost(*batch_[i].first, *batch_[i].second);
                fits = BalanceDrawCuts(std::span(costs.data(), count), output);
            }
            for (size_t i = 0; fits && i < lanes; ++i) {
                const Lane& lane = *lanes_[i + 1];
                const uint32_t used = lane.views[frame_ % kFrames];
                fits = used <= lane.view_count && candidate[i + 1] - candidate[i] <= (lane.view_count - used) / kDrawViews;
            }
            if (fits) cuts = candidate;
            recut = try_upload_cuts && fits;
            if (measure && !try_upload_cuts) {
                if (fits) ++g_perf.balanced_batches;
                else ++g_perf.balance_view_fallbacks;
            }
        } else if (measure) ++g_perf.balance_scope_skips;
    }
    const auto prepared = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const UINT mark = !finish && batch_timing_.Active() ? batch_timing_.Reserve(count,
        [&](size_t i) -> const State& { return *batch_[i].first; }) : BatchTiming::kNone;
    auto* copies = distribute_copies_ && ordinary ? batch_copies_.get() : nullptr;
    if (copies) copies->Reset();
    const uint64_t trace_prepared = trace_start ? BatchStamp() : 0;
    const std::function<void(size_t)> record = [&](size_t i) {
        const uint64_t epoch = hitch::enabled ? hitch::context.load(std::memory_order_relaxed) : 0;
        const uint64_t began = (epoch & 1) ? hitch::Now() : 0;
        auto& lane = *lanes_[i + 1];
        lane.batch_copy = {copies, track};
        RecordLane(lane, cuts[i], cuts[i + 1], finish,
            i == 0 ? mark : BatchTiming::kNone,
            i + 1 == lanes && mark != BatchTiming::kNone ? mark + 1 : BatchTiming::kNone);
        if (copies) lane.batch_copy.drained = copies->Drain();
        lane.batch_copy.queue = nullptr;
        lane.batch_copy.measure = false;
        if (began) {
            const uint64_t ns = hitch::Now() - began;
            if (ns >= 8'000'000 && hitch::context.load(std::memory_order_relaxed) == epoch)
                LOGR("Hitch job=record_lane frame=%llu lane=%zu tid=%lu first=%zu draws=%zu start_ns=%llu ms=%.3f",
                     (unsigned long long)frame_, i + 1, GetCurrentThreadId(), cuts[i], cuts[i + 1] - cuts[i],
                     (unsigned long long)began, hitch::Ms(ns));
        }
    };
    double ahead_ms = 0;
    if (prepare_next) {
        // Start borrows the callable until Wait. Never unwind the current group with workers in flight.
        lane_pool_.Start(lanes, record);
        try {
            const auto start_next = track ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            prepare_next();
            if (track) ahead_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start_next).count();
        } catch (...) {
            lane_pool_.Wait();
            throw;
        }
        hitch::Timer join{hitch::Join};
        lane_pool_.Wait();
    } else {
        hitch::Timer join{hitch::Join};
        lane_pool_.Run(lanes, record);
    }
    // All deferred stores complete at the existing join, before any bindings or GPU lists escape.
    BatchVertexCopies::Submission* row = nullptr;
    if (trace_start && submission_count_ < kSubmissionLimit) {
        row = &submissions_[submission_count_++];
        *row = {frame_, copy_window_, copy_submission_ + 1, count, trace_start, trace_prepared, BatchStamp()};
        if (track) {
            const State& sample = *batch_[count / 2].first;
            row->vs = sample.vs ? sample.vs->hash : 0;
            row->ps = sample.ps ? sample.ps->hash : 0;
            row->color = sample.Reg(kRbColorInfo);
            row->depth = sample.Reg(kRbDepthInfo);
            row->surface = sample.Reg(kRbSurfaceInfo);
            row->tile = sample.Reg(kPaScWindowOffset);
        }
    }
    if (track) {
        BatchVertexCopies::Totals group;
        group.record_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
        group.draws = count;
        group.recut_groups = recut;
        group.ahead_groups = bool(prepare_next);
        group.ahead_ms = ahead_ms;
        for (size_t i = 1; i <= lanes; ++i) {
            const auto& stats = lanes_[i]->batch_copy;
            group.peak_bytes = std::max(group.peak_bytes, stats.written);
            group.written += stats.written;
            group.eligible += stats.eligible;
            group.drained += stats.drained;
            if (row) {
                row->indices += stats.indices;
                row->narrow += stats.narrow;
                row->quads += stats.quads;
            }
        }
        if (row) {
            row->vertices = group.written;
            row->peak = group.peak_bytes;
        }
        copy_totals_.Add(group);
        if (copy_submission_ < copy_early_.size()) copy_early_[copy_submission_].Add(group);
    }
    PublishDrawUploads(lanes);
    if (measure) {
        ++g_perf.parallel_batches;
        g_perf.parallel_draws += count;
        g_perf.prepare_ms += std::chrono::duration<double, std::milli>(prepared - start).count();
        g_perf.record_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - prepared).count();
    }
    if (parent_upload_probe_) {
        const auto began = std::chrono::steady_clock::now();
        parent_upload_probe_->Join();
        parent_probe_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    }
    // the render thread's list so far runs first, then each lane's share in draw order
    const auto submit_start = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    ID3D12CommandList* lists[kLanes] = {};
    L().cl->Close();
    lists[0] = L().cl.Get();
    for (size_t i = 0; i < lanes; i++) lists[i + 1] = lanes_[i + 1]->cl.Get();
    if (lifetime_) JoinLifetime();
    if (row) row->ready = BatchStamp();
    queue_->ExecuteCommandLists(UINT(lanes + 1), lists);
    if (row) row->submitted = BatchStamp();
    if (measure_copies_) ++copy_submission_;
    L().cl->Reset(CurrentFrame().alloc.Get(), nullptr);
    Rebind();
    if (measure) {
        g_perf.parallel_lists += lanes + 1;
        g_perf.parallel_submit_ms += std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - submit_start).count();
    }
    return count;
}

void D3D12Backend::DrawShaderOptions(const State& s, ShaderOptions& vs, ShaderOptions& ps, TextureWords* words) {
    std::copy(std::begin(s.link.export_map), std::end(s.link.export_map), vs.export_map);
    vs.sampler_heap = ps.sampler_heap = true;
    ps.vpos_reg = s.link.vpos_reg;
    if (world_phase_ == WorldPhase::Lower && s.tile_target && ps.vpos_reg >= 0) ps.vpos_reg |= kLocalVpos;
    if (compact_shader_io_ && !ext_) {
        const uint32_t clip = s.Reg(kPaClClipCntl);
        vs.omit_inactive_planes = !(clip & 0x3F) || (clip & (1u << 16));
        ps.unshifted_inputs = true;
    }
    ps.alpha_test = Bits(s.Reg(kRbColorControl), 3, 1) && Bits(s.Reg(kRbColorControl), 0, 3) != 7;
    TextureOptions(s, s.vs->info, vs, words);
    if (s.ps) TextureOptions(s, s.ps->info, ps, words ? words + 1 : nullptr);
    if (ext_) {
        TexFlags(s, s.vs->info, ShaderStage::Vertex, vs.tex_flags);
        if (s.ps) TexFlags(s, s.ps->info, ShaderStage::Pixel, ps.tex_flags);
    }
}

template <D3D12_PIPELINE_STATE_SUBOBJECT_TYPE Type, class Value>
struct alignas(void*) LayeredSubobject {
    D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type = Type;
    Value value{};
};

const std::vector<uint8_t>* D3D12Backend::LayeredVertexCode(const Variant& vs) {
    auto [it, added] = layered_shaders_.try_emplace(&vs);
    if (added) {
        auto entry = std::make_shared<LayeredShader>();
        it->second = entry;
        ShaderInfo info;
        auto hlsl = TranslateLayeredVertexShader(vs.source->code.data(), vs.source->code.size(), vs.opt, info);
        if (FindHlsl(hlsl, L"vs_6_1", entry->dxil)) {
            entry->ready.store(true, std::memory_order_release);
        } else {
            // While DXC prepares the optional variant, the ordinary two-tile replay remains available.
            // The job owns all inputs and results, including across renderer/device teardown.
            Post([entry, hlsl = std::move(hlsl)] {
                if (!CompileHlsl(hlsl, L"vs_6_1", entry->dxil)) entry->dxil.clear();
                entry->ready.store(true, std::memory_order_release);
            });
        }
    }
    const auto& entry = *it->second;
    return entry.ready.load(std::memory_order_acquire) && !entry.dxil.empty() ? &entry.dxil : nullptr;
}

ID3D12PipelineState* D3D12Backend::LayeredPipeline(const PipelineKey& key, const Variant& vs, const Variant& ps) {
    const uint64_t hash = Hash64(&key, sizeof(key));
    auto [first, last] = layered_psos_.equal_range(hash);
    for (auto it = first; it != last; ++it) {
        if (!std::memcmp(&it->second.key, &key, sizeof(key))) return it->second.pipeline.Get();
    }
    // A recording pass may only use the PSOs accepted during its first visit.
    if (layered_recording_) return nullptr;
    const auto* vertex = LayeredVertexCode(vs);
    if (!vertex) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    FillPipelineDesc(key, d);
    struct {
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE, ID3D12RootSignature*> root;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS, D3D12_SHADER_BYTECODE> vs;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS, D3D12_SHADER_BYTECODE> ps;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND, D3D12_BLEND_DESC> blend;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK, UINT> mask;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER, D3D12_RASTERIZER_DESC> raster;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL, D3D12_DEPTH_STENCIL_DESC> depth;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE, D3D12_INDEX_BUFFER_STRIP_CUT_VALUE> cut;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY, D3D12_PRIMITIVE_TOPOLOGY_TYPE> topo;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS, D3D12_RT_FORMAT_ARRAY> rt;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT, DXGI_FORMAT> ds;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC, DXGI_SAMPLE_DESC> samples;
        LayeredSubobject<D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VIEW_INSTANCING, D3D12_VIEW_INSTANCING_DESC> views;
    } stream;
    stream.root.value = d.pRootSignature;
    stream.vs.value = {vertex->data(), vertex->size()};
    stream.ps.value = {ps.dxil.data(), ps.dxil.size()};
    stream.blend.value = d.BlendState;
    stream.mask.value = d.SampleMask;
    stream.raster.value = d.RasterizerState;
    stream.depth.value = d.DepthStencilState;
    stream.cut.value = d.IBStripCutValue;
    stream.topo.value = d.PrimitiveTopologyType;
    std::copy_n(d.RTVFormats, d.NumRenderTargets, stream.rt.value.RTFormats);
    stream.rt.value.NumRenderTargets = d.NumRenderTargets;
    stream.ds.value = d.DSVFormat;
    stream.samples.value = d.SampleDesc;
    const D3D12_VIEW_INSTANCE_LOCATION locations[] = {{0, 0}, {1, 1}};
    stream.views.value = {2, locations, D3D12_VIEW_INSTANCING_FLAG_NONE};
    const D3D12_PIPELINE_STATE_STREAM_DESC desc{sizeof(stream), &stream};
    LayeredPso entry{key, {}};
    const HRESULT hr = layered_device_->CreatePipelineState(&desc, IID_PPV_ARGS(&entry.pipeline));
    if (FAILED(hr)) {
        LOGE("D3D12: shared geometry pipeline %016llx unavailable (%08X)", static_cast<unsigned long long>(hash),
             uint32_t(hr));
    }
    return layered_psos_.emplace(hash, std::move(entry))->second.pipeline.Get();
}

bool D3D12Backend::CanLayerDepthNormal() const {
    return layered_device_ && layered_frame_enabled_ && app::kGame.shared_depth_normal && !ext_ && !cap_ &&
           !open_queries_ && !extended_queries_.Open() && !layered_recording_;
}

// Subresource copies between each array slice and the ordinary EDRAM image must have identical physical
// dimensions, sample positions, formats and quality. The ordinary target can exceed the logical tile size.
bool SameLayeredShape(ID3D12Resource* array, ID3D12Resource* dest) {
    if (!array || !dest) return false;
    D3D12_RESOURCE_DESC a = array->GetDesc(), b = dest->GetDesc();
    return a.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && b.Dimension == a.Dimension &&
           a.DepthOrArraySize == 2 && b.DepthOrArraySize == 1 && a.MipLevels == 1 && b.MipLevels == 1 &&
           a.Format == b.Format && a.Width == b.Width && a.Height == b.Height &&
           a.SampleDesc.Count == b.SampleDesc.Count && a.SampleDesc.Quality == b.SampleDesc.Quality;
}

bool D3D12Backend::PrepareLayeredSurface(Target& t, LayeredSurface& surface) {
    if (SameLayeredShape(surface.array.Get(), t.res.Get())) return true;
    D3D12_RESOURCE_DESC desc = t.res->GetDesc();
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 || desc.DepthOrArraySize != 1)
        return false;
    desc.DepthOrArraySize = 2;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_CLEAR_VALUE clear{};
    clear.Format = t.fmt;
    const auto initial = t.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
    ComPtr<ID3D12Resource> array;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &desc, initial, &clear,
                                             IID_PPV_ARGS(&array)))) return false;
    if (!surface.heap) {
        D3D12_DESCRIPTOR_HEAP_DESC h{};
        h.Type = t.depth ? D3D12_DESCRIPTOR_HEAP_TYPE_DSV : D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        h.NumDescriptors = 1;
        if (FAILED(dev_->CreateDescriptorHeap(&h, IID_PPV_ARGS(&surface.heap)))) return false;
    }
    const auto handle = surface.heap->GetCPUDescriptorHandleForHeapStart();
    if (t.depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC v{};
        v.Format = t.fmt;
        if (t.samples > 1) {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray.ArraySize = 2;
        } else {
            v.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray.ArraySize = 2;
        }
        dev_->CreateDepthStencilView(array.Get(), &v, handle);
    } else {
        D3D12_RENDER_TARGET_VIEW_DESC v{};
        v.Format = t.fmt;
        if (t.samples > 1) {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
            v.Texture2DMSArray.ArraySize = 2;
        } else {
            v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            v.Texture2DArray.ArraySize = 2;
        }
        dev_->CreateRenderTargetView(array.Get(), &v, handle);
    }
    if (surface.array) Release(std::move(surface.array));
    surface.array = std::move(array);
    surface.state = initial;
    return true;
}

bool D3D12Backend::LayeredDrawEligible(const State& s, const DrawArgs& a, const State& clear, PipelineKey& k,
                                       Variant*& vs, Variant*& ps) {
    if (!CanLayerDepthNormalDraw(s, layered_tiles_) || !s.tile_target || !s.vs || !s.ps || !s.consts ||
        !s.fetch || !s.bools || !s.loops || !a.count || !a.streams || !s.vs->info.textures.empty() ||
        !s.ps->info.textures.empty() || (s.Reg(kPaClClipCntl) & 0x3F) || s.link.vpos_reg >= 0 || s.link.motion ||
        s.vs->info.unknown || s.ps->info.unknown || s.vs->info.memexport || s.ps->info.memexport ||
        (s.ps->info.exports & 0xF) != 1 || !Bits(s.Reg(kRbColorMask), 0, 4) ||
        !Bits(s.Reg(kRbDepthControl), 0, 3) || s.Reg(kRbSurfaceInfo) != clear.Reg(kRbSurfaceInfo) ||
        s.Reg(kRbColorInfo) != clear.Reg(kRbColorInfo) || s.Reg(kRbDepthInfo) != clear.Reg(kRbDepthInfo) ||
        Bits(s.Reg(kPaSuScModeCntl), 0, 2) == 3) return false;
    D3D12_PRIMITIVE_TOPOLOGY topo;
    if (!DirectTopology(a.prim, topo)) return false;
    ShaderOptions vs_opt, ps_opt;
    DrawShaderOptions(s, vs_opt, ps_opt);
    vs = EnsureVariant(s.vs, vs_opt);
    ps = EnsureVariant(s.ps, ps_opt);
    if (!vs || !ps) return false;
    k.vs = vs->key;
    k.ps = ps->key;
    k.rt_formats[0] = layered_rt_->fmt;
    k.ds_format = layered_ds_->fmt;
    k.samples = layered_rt_->samples;
    k.topology = TopologyType(topo);
    if ((topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP || topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) &&
        Bits(s.Reg(kPaSuScModeCntl), 21, 1)) k.strip_cut = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
    FillKeyStates(s, layered_rt_->scale, k);
    return LayeredPipeline(k, *vs, *ps) != nullptr;
}

void D3D12Backend::BindLayeredTargets(PipelineKey& k, Bound& b) {
    b = {layered_w_, layered_h_, layered_rt_->scale, layered_rt_, layered_ds_, layered_rt_};
    k.samples = layered_rt_->samples;
    k.rt_formats[0] = layered_rt_->fmt;
    k.ds_format = layered_ds_->fmt;
    const auto rtv = layered_color_.heap->GetCPUDescriptorHandleForHeapStart();
    const auto dsv = layered_depth_.heap->GetCPUDescriptorHandleForHeapStart();
    TargetViews views;
    views.rtv[0] = rtv.ptr;
    views.dsv = dsv.ptr;
    if (Latch(L().binds.targets, views)) L().cl->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
}

bool D3D12Backend::LayeredConstantsAndViewports(const State& s, DrawConstants& c) {
    // Preserve the original per-view floating-point operations and clipping before rasterization. Folding
    // the two transforms into a full-height VS and shifting the viewports caused raw depth sample differences.
    D3D12_VIEWPORT vp[2]{};
    D3D12_RECT sc[2]{};
    for (int i = 0; i < 2; ++i) {
        State local = s;
        if (!LocalizeTiledState(local, MakeReplayTile(layered_tiles_[i]))) return false;
        Bound b{TargetWidth(local), TargetHeight(local), layered_rt_->scale};
        DrawConstants original;
        FillDrawConstants(local, b, original);
        if (!i) c = original;
        std::copy_n(original.ndc_scale, 4, c.clip[2 * i]);
        std::copy_n(original.ndc_offset, 4, c.clip[2 * i + 1]);
        vp[i] = {0, 0, std::ceil(b.w * b.scale), std::ceil(b.h * b.scale), 0, 1};
        sc[i] = HostRect(GuestScissor(local, b.w, b.h), b.scale);
    }
    L().cl->RSSetViewports(2, vp);
    L().cl->RSSetScissorRects(2, sc);
    return true;
}

bool D3D12Backend::InstallLayeredTile(const State& clear, uint32_t i) {
    State s = clear;
    if (!LocalizeTiledState(s, MakeReplayTile(layered_tiles_[i]))) return false;
    uint32_t h = TargetHeight(s);
    Target* rt = ColorTarget(s, 0, h);
    Target* ds = DepthTarget(s, h);
    if (!rt || !ds || !SameLayeredShape(layered_color_.array.Get(), rt->res.Get()) ||
        !SameLayeredShape(layered_depth_.array.Get(), ds->res.Get())) return false;
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::TileRestore);
    auto install = [&](Target& dest, LayeredSurface& source, UINT planes) {
        ApplySpanClear(dest);
        Transition(source.array.Get(), source.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(dest.res.Get(), dest.state, D3D12_RESOURCE_STATE_COPY_DEST);
        for (UINT p = 0; p < planes; ++p) {
            D3D12_TEXTURE_COPY_LOCATION from{source.array.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            D3D12_TEXTURE_COPY_LOCATION to{dest.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            from.SubresourceIndex = i + 2 * p;
            to.SubresourceIndex = p;
            L().cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
        }
    };
    install(*rt, layered_color_, 1);
    install(*ds, layered_depth_, 2);
    Unbind();
    return true;
}

bool D3D12Backend::BeginLayeredDepthNormal(const State& clear, std::span<const Rect, 2> tiles,
                                          const float color[4], float z, uint32_t stencil, size_t count,
                                          const SharedTileDraws& visit, const SharedTileBatches& batches) {
    layered_pending_ = 0;
    ++layered_work_.attempts;
    layered_work_.upper_candidates += count;
    if (!CanLayerDepthNormal() || !count || !visit || !batches || !clear.tile_target || !std::isfinite(scale_) ||
        scale_ < 1 || scale_ != std::floor(scale_)) return false;
    std::copy(tiles.begin(), tiles.end(), layered_tiles_);
    if (tiles[0].x1 || tiles[0].y1 || tiles[1].x1 || tiles[0].x2 <= 0 ||
        tiles[0].x2 != tiles[1].x2 || tiles[1].y1 <= 0 || tiles[1].y1 > tiles[0].y2 ||
        tiles[1].y2 <= tiles[0].y2 || tiles[1].y1 != MakeReplayTile(tiles[1]).y) return false;
    layered_w_ = uint32_t(tiles[0].x2);
    layered_h_ = uint32_t(tiles[1].y2);
    for (int i = 0; i < 2; ++i) {
        State s = clear;
        if (!LocalizeTiledState(s, MakeReplayTile(tiles[i]))) return false;
        uint32_t w = TargetWidth(s), h = TargetHeight(s);
        Rect sc = GuestScissor(s, w, h);
        // Native Clear passes nullptr as its rect list in precisely this case and clears the full physical
        // attachment, including padding outside the lower tile's logical height. The copy below may do likewise.
        if (w != layered_w_ || h != uint32_t(tiles[i].y2 - tiles[i].y1) ||
            sc.x1 || sc.y1 || sc.x2 != int32_t(w) || sc.y2 != int32_t(h)) return false;
        if (!i) {
            layered_rt_ = ColorTarget(s, 0, h);
            layered_ds_ = DepthTarget(s, h);
        }
    }
    if (!layered_rt_ || !layered_ds_ || layered_rt_->samples != layered_ds_->samples ||
        layered_rt_->w != layered_ds_->w || layered_rt_->h != layered_ds_->h ||
        layered_rt_->scale != scale_ || layered_ds_->scale != scale_ ||
        !PrepareLayeredSurface(*layered_rt_, layered_color_) || !PrepareLayeredSurface(*layered_ds_, layered_depth_))
        return false;
    size_t checked = 0;
    if (!visit([&](const State& s, const DrawArgs& a) {
        PipelineKey key;
        Variant *vs = nullptr, *ps = nullptr;
        ++checked;
        return LayeredDrawEligible(s, a, clear, key, vs, ps);
    }) || checked != count) return false;
    Transition(layered_color_.array.Get(), layered_color_.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(layered_depth_.array.Get(), layered_depth_.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    L().cl->ClearRenderTargetView(layered_color_.heap->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
    L().cl->ClearDepthStencilView(layered_depth_.heap->GetCPUDescriptorHandleForHeapStart(),
                                 D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1 - z, uint8_t(stencil), 0, nullptr);
    layered_recording_ = true;
    size_t drawn = 0;
    const bool recorded = batches([&](size_t n, const DrawSource& source) {
        if (!n || n > count - drawn || !RecordLayeredBatch(n, source)) return false;
        drawn += n;
        return true;
    });
    layered_recording_ = false;
    Unbind();
    // Even a mid-recording failure affects only sidecar textures. Ordinary replay starts from the native clear.
    if (!recorded || drawn != count || !InstallLayeredTile(clear, 0)) return false;
    layered_pending_ = drawn;
    ++layered_work_.top_installed;
    layered_work_.upper_installed_draws += drawn;
    return true;
}

bool D3D12Backend::RecordLayeredBatch(size_t count, const DrawSource& draws) {
    // DrawBatch performs the normal descriptor-budget check, records immutable draws on its own
    // lanes, joins them in draw order and publishes the worker upload entries before returning.
    DrawBatch(count, draws, {});
    const size_t serial = std::exchange(lanes_[0]->layered_completed, 0);
    size_t worker = 0;
    for (size_t i = 1; i < lanes_.size(); ++i) worker += std::exchange(lanes_[i]->layered_completed, 0);
    layered_work_.worker_draws += worker;
    layered_work_.serial_draws += serial;
    layered_work_.worker_batches += worker != 0;
    layered_work_.serial_batches += serial != 0;
    // Rejected/failed draws never set this lane's completion. Partial work is confined to our arrays.
    return worker + serial == count;
}

bool D3D12Backend::RestoreLayeredDepthNormal(const State& clear) {
    if (!layered_pending_ || !CanLayerDepthNormal() || !InstallLayeredTile(clear, 1)) {
        layered_work_.lower_fallback_draws += layered_pending_;
        return false;
    }
    ++layered_work_.bottom_installed;
    layered_submissions_saved_ += layered_pending_;
    layered_pending_ = 0;
    return true;
}

void D3D12Backend::EndLayeredDepthNormal() {
    layered_rt_ = layered_ds_ = nullptr;
    layered_pending_ = 0;
}

void D3D12Backend::ReportLayeredWork() {
    const LayeredWork w = std::exchange(layered_work_, {});
    const uint64_t ordinary_draws = 2 * (w.upper_candidates - w.upper_installed_draws) + w.lower_fallback_draws;
    LOGR("Shared depth/normal recording: worker %llu draws/%llu batches, serial %llu draws/%llu batches; "
         "prefixes attempted/top installed/bottom installed %llu/%llu/%llu; ordinary fallback draws %llu",
         (unsigned long long)w.worker_draws, (unsigned long long)w.worker_batches,
         (unsigned long long)w.serial_draws, (unsigned long long)w.serial_batches,
         (unsigned long long)w.attempts, (unsigned long long)w.top_installed,
         (unsigned long long)w.bottom_installed, (unsigned long long)ordinary_draws);
}

void D3D12Backend::Draw(const State& s, const DrawArgs& a) {
    if (!a.count) return;
    // a cull of both faces draws nothing
    if (Bits(s.Reg(kPaSuScModeCntl), 0, 2) == 3) return;
    if (!s.vs || !s.consts || !s.fetch) {
        RejectExtended(QueryStatus::Failed, "missing draw inputs");
        return;
    }
    auto timing = OnRenderThread() ? serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Draw)
                                  : SerialTiming::Scope{};
    if (extended_queries_.Measuring()) {
        const char* unsupported = nullptr;
        if (open_queries_) unsupported = "mixed scalar and extended queries";
        else if (ext_) unsupported = "renderer extension";
        else if (s.ps) unsupported = "pixel shader";
        else if (Bits(s.Reg(kRbDepthControl), 0, 1)) unsupported = "stencil enabled";
        else if (Bits(s.Reg(kRbDepthControl), 2, 1)) unsupported = "depth writes enabled";
        else if (s.Reg(kRbColorControl) & 0x18) unsupported = "alpha test or alpha-to-coverage";
        else if (s.vs->info.unknown || s.vs->info.memexport) unsupported = "unsupported vertex shader operations";
        else if (HostSamples(SurfaceSamples(s)) != SurfaceSamples(s)) unsupported = "sample count override";
        if (unsupported) {
            RejectExtended(QueryStatus::Unsupported, unsupported);
        } else {
            RetireExtended();
            // Submission happens before any state for this draw is bound, and no hardware query is open yet.
            if (!extended_queries_.Available()) {
                Submit(true);
                RetireExtended();
            }
            if (!extended_queries_.Available()) RejectExtended(QueryStatus::Failed, "query pool unavailable");
        }
    }
    // EndDraw on every way out
    struct DrawScope {
        Extension* ext;
        ~DrawScope() {
            if (ext) ext->EndDraw();
        }
    } scope{ext_};
    if (ext_) ext_->BeginDraw(s);
    ShaderOptions vs_opt, ps_opt;
    auto* words = combined_renderer_ && !ext_ && !cap_ ? L().draw_texture_words : nullptr;
    DrawShaderOptions(s, vs_opt, ps_opt, words);
    Variant* vs = EnsureVariant(s.vs, vs_opt);
    // no pixel shader: a depth only draw
    Variant* ps = s.ps ? EnsureVariant(s.ps, ps_opt) : nullptr;
    if (!vs || (s.ps && !ps) || (!vs->info.fetches.empty() && !a.streams)) {
        RejectExtended(QueryStatus::Failed, "shader or vertex streams unavailable");
        return;
    }
    if (vs->info.unknown || vs->info.memexport) {
        RejectExtended(QueryStatus::Unsupported, "unsupported vertex shader variant");
    }
    static const ShaderInfo kNoPixelShader;
    const ShaderInfo& ps_info = ps ? ps->info : kNoPixelShader;
    const bool share_upload = !OnRenderThread() && !ext_ && !cap_ && !a.fenced && a.snapshot &&
        !vs->info.unknown && !vs->info.memexport && vs->info.fetches.size() <= kConstBytes / sizeof(VertexFetchConstant);
    // A combined draw's unique snapshot is never replayed. Its mapped input can still be pinned.
    const bool cache_upload = share_upload && !world_single_submission_;
    const bool native16 = NativeStrip16(native_strip16_ && !layered_recording_ && !ext_ && !cap_, s, a);
    const DrawUploadKey upload_key = cache_upload ? UploadKey(a, vs->info, vs->key, native16) : DrawUploadKey{};
    // A cache hit still needs room for the texture tables and its separate bounded raw view.
    // Worker batches admit the full conservative budget before any lane starts recording.
    const uint32_t used_views = L().views[frame_ % kFrames];
    const bool view_room = used_views <= L().view_count &&
        kDrawViews <= L().view_count - used_views;
    const DrawUpload* reuse = cache_upload && view_room ? FindDrawUpload(upload_key) : nullptr;
    if (cache_upload && diag::Perf()) ++L().perf.shared_calls;
    // the draw's vertices land in the chunk its vertex view covers
    // DrawUploadRoom never exceeds kDrawUploads. Only inspect the individual streams near a chunk boundary.
    uint64_t aligned;
    if (!FitsUpload(LaneRing(), kDrawUploads, 16, aligned))
        RingRoom(reuse ? 3 * kConstBytes : DrawUploadRoom(a, vs->info, !OnRenderThread() && !ext_ && !cap_), 16);
    uint32_t origin = 0;
    const auto* mapped = native16 && !reuse && share_upload && view_room && city_pool_.Count() &&
        !layered_recording_ && !L().lifetime_events ?
        city_pool_.Pin(a, vs->info, L().city_pins[frame_ % kFrames], origin, small_city_ && world_single_submission_,
                       city36_ && world_single_submission_) : nullptr;
    const bool shadow = (shadow_views_ || shadow_bypass_) && native16 && view_room && !reuse && !mapped &&
        !L().lifetime_events && !L().sparse_observers && vs->info.fetches.size() == 1 &&
        a.streams[0].fetch.stride == 28 && app::kGame.shadow_map_side(s);
    const bool defer_vertices = shadow && a.fenced && shadow_views_;
    if (mapped) {
        DrawUpload view{};
        view.vertices = static_cast<ID3D12Resource*>(mapped->resource);
        view.vertex_size = mapped->capacity;
        BindViews(s, vs->info, ps_info, &view, words);
    } else {
        BindViews(s, vs->info, ps_info, reuse, words, defer_vertices);
    }

    PipelineKey k;
    k.vs = vs->key;
    k.ps = ps ? ps->key : 0;
    Bound bound;
    PipelineKey unbound = k;
    if (layered_recording_) {
        BindLayeredTargets(k, bound);
    } else if (!BindDrawTargets(s, ps_info, k, bound)) {
        RejectExtended(QueryStatus::Failed, "draw targets unavailable");
        return;
    }
    if (ext_ && ext_->Bound(*this, s, bound.rt, bound.ds)) {
        k = unbound;
        if (!BindTargets(s, ps_info, k, bound)) return;
    }
    // Sixteen opt-in pairs cover eight material draws replayed for each of two tiles.
    const bool capture_draw = cap_ && bound.rt && cap_shader_key_ && k.ps == cap_shader_key_ && cap_shader_draws_ < 16;
    // Saving a target submits the list this draw's views and targets were set on. Extra before-draw snapshots
    // must happen here too, before index/constant uploads, then restore both sets of bindings on the fresh list.
    bool capture_rebind = cap_ && bound.rt && CapStep(bound.rt);
    if (capture_draw) {
        ++cap_shader_draws_;
        char name[64];
        std::snprintf(name, sizeof(name), "%04u_shader_before_%016llx", cap_i_,
                     static_cast<unsigned long long>(k.ps));
        CapSave(*bound.rt, name, bound.rt->range);
        capture_rebind = true;
    }
    if (capture_rebind) {
        BindViews(s, vs->info, ps_info);
        BindTargets(s, ps_info, k, bound);
    }
    FillKeyStates(s, bound.scale, k);
    if (!k.ds_format) k.depth_control = 0;
    else if ((k.depth_control & 6) == 2 && app::kGame.force_depth_write && app::kGame.force_depth_write(s, a))
        k.depth_control |= 4;
    D3D12_PRIMITIVE_TOPOLOGY topo;
    uint32_t count = 0;
    uint32_t min = 0;
    uint32_t max = 0;
    if (a.fences != L().draw_fences) {
        L().draw_fences = a.fences;
        L().upload_epoch++;
        if (diag::Perf()) ++L().perf.fence_epochs;
    }
    if (reuse) {
        BindDrawUpload(*reuse, topo, count, min, max);
    } else if (!UploadIndices(a, topo, count, min, max, native16, mapped != nullptr)) {
        RejectExtended(QueryStatus::Failed, "indices unavailable");
        return;
    }
    if (shadow) {
        // Use the bounds from the actual uploaded indices. The guest remains
        // leased and fences advance normally even when the raw input is private.
        mapped = city_pool_.PinShadow(a, vs->info, min, max, L().city_pins[frame_ % kFrames], origin,
                                      L().shadow, shadow_views_, mem::SnapshotSpanUnchanged);
        if (defer_vertices) {
            if (mapped) {
                L().vertex_chunk = static_cast<ID3D12Resource*>(mapped->resource);
                L().vertex_size = mapped->capacity;
            }
            BindRawVertices();
        }
    }
    k.topology = TopologyType(topo);
    bool strip = topo == D3D_PRIMITIVE_TOPOLOGY_LINESTRIP || topo == D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    // PA_SU_SC_MODE_CNTL multi_prim_ib_ena: strips restart at an all ones index
    if (strip && Bits(s.Reg(kPaSuScModeCntl), 21, 1))
        k.strip_cut = L().index_view.Format == DXGI_FORMAT_R16_UINT ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF
                                                                    : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF;
    ID3D12PipelineState* pso = nullptr;
    if (hd_ui_ && ps && !ext_ && !layered_recording_ && !s.tile_target && !g_shader_hooks &&
        app::kGame.ui_pair && app::kGame.ui_shader && app::kGame.ui_pair(k.vs, k.ps)) {
        if (auto* ui = UiVariant(*ps)) {
            PipelineKey enhanced = k;
            enhanced.ps = ui->key;
            pso = EnsurePipeline(enhanced, *vs, ui);
            if (pso) { k = enhanced; ps = ui; }
        }
    }
    if (!pso) pso = layered_recording_ ? LayeredPipeline(k, *vs, *ps) : EnsurePipeline(k, *vs, ps);
    if (!pso) {
        RejectExtended(QueryStatus::Failed, "draw pipeline unavailable");
        return;
    }
    ID3D12PipelineState* total_pso = nullptr;
    if (extended_queries_.Measuring()) {
        PipelineKey total = k;
        total.color_mask = 0;
        // With neither a pixel shader nor a depth test, rasterization can be skipped entirely.
        // ALWAYS counts covered samples without writing the existing depth or stencil.
        total.depth_control = 0x72;
        total.stencil = 0;
        // Keep the original attachments, rasterization and sample count; the probe cannot write any of them.
        if (!bound.ds) RejectExtended(QueryStatus::Unsupported, "depth attachment unavailable");
        else {
            total_pso = EnsurePipeline(total, *vs, ps);
            if (!total_pso) RejectExtended(QueryStatus::Failed, "total probe pipeline unavailable");
        }
    }
    if (diag::Perf()) ++L().perf.successful_draws;

    DrawConstants c{};
    if (layered_recording_) {
        if (!LayeredConstantsAndViewports(s, c)) return;
    } else {
        FillDrawConstants(s, bound, c);
        if (world_phase_ == WorldPhase::Lower && s.tile_target) c.ndc_offset[3] = float(world_origin_y_);
    }
    AdjustOpaqueAlpha(s, a, count, c);
    c.base_vertex = a.base_vertex;
    std::copy(std::begin(L().draw_samplers[0]), std::end(L().draw_samplers[0]), c.vs_samplers);
    std::copy(std::begin(L().draw_samplers[1]), std::end(L().draw_samplers[1]), c.ps_samplers);
    // the source factor of colour 0, 1 without blending
    uint32_t b0 = k.blend[0];
    uint32_t src_blend = (b0 & 0x1FFF1FFF) != 0x00010001 ? Bits(b0, 0, 5) : 1;
    D3D12_GPU_VIRTUAL_ADDRESS fetch;
    if (mapped) {
        auto& constants = L().stream_consts;
        constants.resize(vs->info.fetches.size());
        for (size_t i = 0; i < constants.size(); ++i) {
            constants[i] = a.streams[i].fetch;
            constants[i].format |= a.streams[i].endian << 8;
            constants[i].address += origin;
        }
        fetch = HeldConstants(kRootFetch, constants.data(), uint32_t(constants.size() * sizeof(VertexFetchConstant)));
        ++L().mapped_draws;
        L().mapped_bytes += shadow ? uint64_t(max - min + 1) * 28 : a.streams[0].size - a.streams[0].first;
    } else {
        L().count_shadow = shadow && shadow_bypass_;
        fetch = reuse ? reuse->fetch : UploadStreams(a, vs->info, min, max,
            k.strip_cut == D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF);
        L().count_shadow = false;
    }
    BindConstants(s, fetch, c, bound.rt, src_blend, a.vertex_parent ? reuse : nullptr);
    if (cache_upload && !reuse && !mapped) RememberDrawUpload(upload_key, topo, count, min, max, fetch, a.vertex_parent ? &s : nullptr);
    if (L().lifetime_events) LifetimeVertexRead(a, vs->info, min, max, native16,
        k.strip_cut != D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED, reuse);
    if (reuse && diag::Perf()) {
        ++L().perf.shared_hits;
        L().perf.shared_bytes[0] += reuse->indices.SizeInBytes;
        L().perf.shared_bytes[1] += reuse->vertex_bytes;
    }
    D3D12_VIEWPORT vp{0, 0, std::ceil(bound.w * bound.scale), std::ceil(bound.h * bound.scale), 0, 1};
    D3D12_RECT sc = HostRect(GuestScissor(s, bound.w, bound.h), bound.scale);
    if (!layered_recording_) {
        presentation_.PlaceDraw(s, a, bound.w, bound.h, vp.TopLeftX, vp.Width, sc);
        if (Latch(L().binds.viewport, vp)) L().cl->RSSetViewports(1, &vp);
        if (Latch(L().binds.scissor, sc)) L().cl->RSSetScissorRects(1, &sc);
    }
    float blend[4];
    for (uint32_t i = 0; i < 4; i++) blend[i] = s.RegF(kRbBlendRed + i);
    if (Latch(L().binds.blend, blend)) L().cl->OMSetBlendFactor(blend);
    uint32_t stencil_ref = Bits(s.Reg(kRbStencilRefMask), 0, 8);
    if (Latch(L().binds.stencil_ref, stencil_ref)) L().cl->OMSetStencilRef(stencil_ref);
    if (Latch(L().binds.pso, pso)) L().cl->SetPipelineState(pso);
    if (Latch(L().binds.topology, topo)) L().cl->IASetPrimitiveTopology(topo);
    uint32_t pair = total_pso && extended_queries_.Measuring() ? extended_queries_.Record(fence_value_ + 1)
                                                            : OcclusionQueries::kNoSlot;
    if (pair != OcclusionQueries::kNoSlot) {
        uint32_t first = pair * 2;
        L().cl->SetPipelineState(total_pso);
        L().cl->BeginQuery(extended_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, first);
        L().cl->DrawIndexedInstanced(count, 1, 0, 0, 0);
        L().cl->EndQuery(extended_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, first);
        L().cl->SetPipelineState(pso);
        L().cl->BeginQuery(extended_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, first + 1);
        L().cl->DrawIndexedInstanced(count, 1, 0, 0, 0);
        L().cl->EndQuery(extended_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, first + 1);
        L().cl->ResolveQueryData(extended_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, first, 2,
                                extended_query_read_.Get(), uint64_t(first) * sizeof(uint64_t));
    } else {
        if (extended_queries_.Measuring()) RejectExtended(QueryStatus::Failed, "query pair unavailable");
        const bool outside = combined_renderer_ && native16 && share_upload && !layered_recording_ &&
            !open_queries_ && !extended_queries_.Open() && !g_shader_hooks && !vs_opt.motion &&
            app::kGame.outside_rigid_tile && app::kGame.outside_rigid_tile(s, a, c, min, max);
        if (cap_ && cap_samples_ && !outside && !open_queries_ && !extended_queries_.Open() &&
            cap_sample_steps_.size() < kCaptureSamples) {
            const UINT slot = UINT(cap_sample_steps_.size());
            cap_sample_steps_.push_back(cap_i_);
            L().cl->BeginQuery(cap_sample_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
            L().cl->DrawIndexedInstanced(count, 1, 0, 0, 0);
            L().cl->EndQuery(cap_sample_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, slot);
        } else if (!outside) L().cl->DrawIndexedInstanced(count, 1, 0, 0, 0);
        else ++L().outside_draws;
    }
    L().binds.valid = true;
    if (layered_recording_) ++L().layered_completed;
    if (cap_) {
        uint32_t rt = bound.rt ? bound.rt->surface.base : 0;
        uint32_t ds = bound.ds ? bound.ds->surface.base : 0;
        std::fprintf(cap_, "%04u draw prim %u count %u into %ux%u rt %u ds %u vs %016llx ps %016llx\n", cap_i_++,
                     a.prim, count, bound.w, bound.h, rt, ds, static_cast<unsigned long long>(k.vs),
                     static_cast<unsigned long long>(k.ps));
        CapState(s);
        CaptureOpaqueAlpha(cap_, s, c);
        CapShader(s.vs, vs_opt, k.vs);
        if (s.ps) CapShader(s.ps, ps_opt, k.ps);
        CapConstants("vs", s.consts, vs->info);
        CapConstants("ps", s.consts + kConstBytes, ps_info);
        CapStreams(a, vs->info, min, max);
        for (uint32_t i = 0; i < vs->info.textures.size(); i++) {
            const TextureBinding& b = vs->info.textures[i];
            uint32_t fetch[6];
            ReadFetch(s, b.fetch, fetch);
            xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
            bool resolve = FindResolved(t, b, ShaderStage::Vertex, i) != nullptr;
            std::fprintf(cap_, "     vs tex %u fetch %u at %08X format %u %ux%u%s\n", i, uint32_t(b.fetch),
                         t.base, uint32_t(t.format), t.width, t.height, resolve ? " resolve" : "");
            CapFetch(fetch, t);
        }
        // what each pixel shader fetch reads: a resolve, or guest memory
        for (uint32_t i = 0; i < ps_info.textures.size(); i++) {
            uint32_t fetch[6];
            ReadFetch(s, ps_info.textures[i].fetch, fetch);
            xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
            bool resolve = FindResolved(t, ps_info.textures[i], ShaderStage::Pixel, i) != nullptr;
            std::fprintf(cap_, "     tex %u at %08X format %u %ux%u%s\n", i, t.base, uint32_t(t.format), t.width,
                         t.height, resolve ? " resolve" : "");
            CapFetch(fetch, t);
        }
        CapPixel(bound, cap_i_ - 1);
    }
    if (capture_draw) {
        char name[64];
        std::snprintf(name, sizeof(name), "%04u_shader_after_%016llx", cap_i_ - 1,
                     static_cast<unsigned long long>(k.ps));
        CapSave(*bound.rt, name, bound.rt->range);
    }
}

// D3D Clear, within the scissor: a whole target clear also clears the targets its EDRAM range holds
void D3D12Backend::Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
                         const Rect* rect) {
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Clear);
    g_perf.clears++;
    uint32_t height = TargetHeight(s);
    uint32_t width = TargetWidth(s);
    Rect r = GuestScissor(s, width, height);
    if (rect) {
        r = {std::max(r.x1, rect->x1), std::max(r.y1, rect->y1), std::min(r.x2, rect->x2), std::min(r.y2, rect->y2)};
    }
    if (r.x1 >= r.x2 || r.y1 >= r.y2) return;
    bool whole = r.x1 == 0 && r.y1 == 0 && r.x2 == int32_t(width) && r.y2 == int32_t(height);
    if (cap_) {
        std::fprintf(cap_, "%04u clear flags %X colour %g %g %g %g z %g stencil %u rect %d %d %d %d\n", cap_i_++, flags,
                     color[0], color[1], color[2], color[3], z, stencil, r.x1, r.y1, r.x2, r.y2);
        CapState(s);
    }
    auto clear = [&](Target* t, uint32_t which) {
        if (!t) return;
        if (cap_ && !t->depth) CapStep(t);
        D3D12_RECT host = HostRect(r, t->scale);
        ClearTarget(*t, which, color, z, uint8_t(stencil), whole ? nullptr : &host, whole ? 0 : 1);
        if (whole) ClearSpan(*t, which, color, z, uint8_t(stencil));
    };
    const bool zero_color = flags == 1 && color[0] == 0 && color[1] == 0 && color[2] == 0 && color[3] == 0;
    // Defer the world color clear until both lighting passes have consumed the normals.
    if (!(WorldLighting() && s.tile_target && zero_color)) {
        for (uint32_t i = 0; i < 4; i++) {
            if (flags >> i & 1) clear(ColorTarget(s, i, height), 1u << i);
        }
    }
    if (flags & (kClearZ | kClearStencil)) clear(DepthTarget(s, height), flags & (kClearZ | kClearStencil));
    if (!ext_ && zero_color && app::kGame.zero_depth_alias) {
        Surface alias{};
        uint32_t rows = 0;
        if (app::kGame.zero_depth_alias(s, r, alias, rows)) {
            // ClearSpan only knows existing targets of the same type. Materialize this alias even on
            // the first frame. An allocation reused by a shorter tile can be taller than the cleared rect.
            if (Target* ds = EnsureTarget(alias, true, alias.pitch, rows)) {
                D3D12_RECT region = HostRect({0, 0, int32_t(alias.pitch), int32_t(rows)}, ds->scale);
                ClearTarget(*ds, kClearZ | kClearStencil, color, 0, 0, &region, 1);
                if (cap_) std::fprintf(cap_, "     depth alias %u %ux%u z 0 stencil 0\n", alias.base, alias.pitch, rows);
            }
        }
    }
}

// D3D Resolve: the target's rect to the texture at dst_base, held on the host and read in place of guest memory
void D3D12Backend::Resolve(const State& s, const ResolveArgs& args) {
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Resolve);
    ResolveArgs r = args;
    if (!ClipResolveToTiles(r, s.predicated)) return;
    g_perf.resolves++;
    uint32_t height = std::max<uint32_t>(TargetHeight(s), uint32_t(r.rect.y2));
    Target* src = r.source < 4 ? ColorTarget(s, r.source, height) : DepthTarget(s, height);
    if (src) ApplySpanClear(*src);
    const xenos::FormatInfo& fi = xenos::Info(xenos::TexFormat(r.dst_format));
    if (src && src->range != 1 && ext_) ext_->Resolve(*this, *src);
    if (src && cap_) {
        std::fprintf(cap_, "%04u resolve %s %u to %08X format %u\n", cap_i_, src->depth ? "depth" : "colour",
                     src->surface.base, r.dst_base, r.dst_format);
        std::fprintf(cap_, "     rect %d %d %d %d at %d %d bias %d clear %X colour %g %g %g %g z %g\n", r.rect.x1,
                     r.rect.y1, r.rect.x2, r.rect.y2, r.dst_x, r.dst_y, r.exp_bias, r.clear, r.clear_color[0],
                     r.clear_color[1], r.clear_color[2], r.clear_color[3], r.clear_z);
        CapState(s);
        char name[48];
        std::snprintf(name, sizeof(name), "%04u_resolve_%08X", cap_i_++, r.dst_base);
        CapSave(*src, name, 1);
    }
    if (src && fi.block == 1 && fi.convert != xenos::Convert::Unsupported) {
        uint32_t w = std::max(r.dst_pitch, 1u);
        uint32_t h = std::max(r.dst_height, 1u);
        const float dst_scale = !ext_ ? src->scale : scale_;
        Resolved& dst = EnsureResolved(WorldResolveKey(r.dst_base, src->key), fi.host, w, h, r.dst_faces, dst_scale);
        dst.copied = -1;
        if (dst.res) CopyResolve(*src, dst, r);
        if (cap_ && dst.res) CapRaw(dst, std::to_string(cap_i_ - 1) + "_raw_" + std::to_string(r.dst_base));
        if (cap_ && dst.res && cap_resolve_base_ && r.dst_base == cap_resolve_base_ && dst.faces == 1 &&
            cap_resolve_images_ < 8) {
            ++cap_resolve_images_;
            char name[64];
            std::snprintf(name, sizeof(name), "%04u_destination_%08X", cap_i_ - 1, r.dst_base);
            const auto desc = dst.res->GetDesc();
            // Existing resolve BMPs show the source before copy; this opt-in view shows the actual destination
            // after copy, including unchanged texels outside the copied rectangle. No display gamma or swizzle.
            CapSave(dst.res.Get(), dst.state, dst.format, 1, false, uint32_t(desc.Width), desc.Height, 1, name);
        }
        auto read = cpu_reads_.find(r.dst_base);
        if (read != cpu_reads_.end()) ReadBackResolve(read->second, dst);
    } else if (src) {
        static bool logged = false;
        if (!std::exchange(logged, true)) LOGR("D3D12: resolve to format %u left out", r.dst_format);
    }
    // the copy clears only the rect it copied, as a title resolving tile by tile needs
    if (src && r.clear) {
        const Rect& c = r.rect;
        bool whole = c.x1 <= 0 && c.y1 <= 0 && c.x2 >= int32_t(TargetWidth(s)) && c.y2 >= int32_t(height);
        D3D12_RECT host = HostRect(c, src->scale);
        uint8_t stencil = uint8_t(r.clear_stencil);
        ClearTarget(*src, r.clear, r.clear_color, r.clear_z, stencil, whole ? nullptr : &host, whole ? 0 : 1);
        if (whole) ClearSpan(*src, r.clear, r.clear_color, r.clear_z, stencil);
    }
}

bool Fits(const Resolved& r, DXGI_FORMAT format, uint32_t w, uint32_t h, uint32_t faces, float scale) {
    return r.res && r.format == format && r.width == w && r.height == h && r.faces == faces && r.scale == scale;
}

// the host texture read in place of guest memory; an address taking turns between formats or sizes (a depth and a
// colour resolve to one address each frame) keeps its other textures instead of making them every time
Resolved& D3D12Backend::EnsureResolved(uint64_t key, DXGI_FORMAT format, uint32_t w, uint32_t h, uint32_t faces, float scale) {
    constexpr size_t kSpares = 2;
    Resolved& dst = resolved_[key];
    if (Fits(dst, format, w, h, faces, scale)) return dst;
    for (auto it = spare_resolved_.find(key); it != spare_resolved_.end() && it->first == key;) {
        auto next = std::next(it);
        if (it->second.scale != scale) {
            DropSpare(it);
        } else if (Fits(it->second, format, w, h, faces, scale)) {
            std::swap(dst, it->second);
            return dst;
        }
        it = next;
    }
    if (dst.res) {
        if (spare_resolved_.count(key) == kSpares) DropSpare(spare_resolved_.find(key));
        spare_resolved_.emplace(key, std::move(dst));
        dst = {};
    }
    if (free_rtv_.empty() && !spare_resolved_.empty()) DropSpare(spare_resolved_.begin());
    if (free_rtv_.empty()) {
        LOGE("D3D12: no free RTV descriptor for %ux%u resolve", w, h);
        return dst;
    }
    dst.format = format;
    dst.width = w;
    dst.height = h;
    dst.faces = faces;
    dst.scale = scale;
    uint32_t hw = uint32_t(std::ceil(w * scale));
    uint32_t hh = uint32_t(std::ceil(h * scale));
    D3D12_RESOURCE_DESC d = TextureDesc(format, hw, hh, faces);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    dst.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, dst.state, nullptr,
                                             IID_PPV_ARGS(&dst.res)))) {
        LOGE("D3D12: resolve texture %ux%u format %u failed", hw, hh, unsigned(format));
        return dst;
    }
    dst.view = free_rtv_.back();
    free_rtv_.pop_back();
    dev_->CreateRenderTargetView(dst.res.Get(), nullptr, Rtv(dst.view));
    return dst;
}

void D3D12Backend::DropSpare(std::unordered_multimap<uint64_t, Resolved>::iterator it) {
    Release(it->second.res);
    free_rtv_.push_back(it->second.view);
    spare_resolved_.erase(it);
}

// guest memory at base is read again
void D3D12Backend::DropResolved(uint32_t base) {
    std::erase_if(resolved_, [&](auto& entry) {
        Resolved& r = entry.second;
        if (uint32_t(entry.first) != base) return false;
        if (r.res) {
            Release(r.res);
            free_rtv_.push_back(r.view);
        }
        return true;
    });
    for (auto it = spare_resolved_.begin(); it != spare_resolved_.end();) {
        auto next = std::next(it);
        if (uint32_t(it->first) == base) DropSpare(it);
        it = next;
    }
    // a kept table may show the resolve
    Unbind();
}

// D3DX copies through guest memory: a resolve's copy is made here and kept like the resolve, any other copy leaves
// the destination to guest memory
void D3D12Backend::Copy(const CopyArgs& c) {
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Copy);
    xenos::TextureFetch src = xenos::DecodeTextureFetch(c.src);
    xenos::TextureFetch dst = xenos::DecodeTextureFetch(c.dst);
    if (!dst.base) {
        LatchCpuRead(c.src);
        return;
    }
    if (dst.mip_min || src.base == dst.base) return;
    std::vector<uint64_t> keys;  // the source's resolves, one per target key
    for (auto& [key, r] : resolved_) {
        if (!ext_ && (key >> 32) >= kWorldUpperKey) continue;
        if (uint32_t(key) == src.base && !src.mip_min && r.res) keys.push_back(key >> 32);
    }
    const xenos::FormatInfo& fi = xenos::Info(dst.format);
    if (keys.empty() || fi.convert == xenos::Convert::Unsupported) {
        DropResolved(dst.base);
        return;
    }
    // a block compressed destination is held uncompressed
    DXGI_FORMAT host = fi.block > 1 ? DXGI_FORMAT_R8G8B8A8_UNORM : fi.host;
    Rect from = c.src_rect;
    if (from.x2 <= from.x1 || from.y2 <= from.y1) from = {0, 0, int32_t(src.width), int32_t(src.height)};
    Rect to = c.dst_rect;
    if (to.x2 <= to.x1 || to.y2 <= to.y1) to = {0, 0, int32_t(dst.width), int32_t(dst.height)};
    for (uint64_t key : keys) {
        Resolved& out = EnsureResolved(ResolvedKey(dst.base, key), host, dst.width, dst.height, 1, scale_);
        out.copied = int32_t(dst.format);
        if (out.res) CopyResolved(resolved_[ResolvedKey(src.base, key)], out, from, to);
    }
}

// from's rect over to's, filtered as D3DX's linear and box filters do
void D3D12Backend::CopyResolved(Resolved& from, Resolved& to, const Rect& src, const Rect& dst) {
    to.revision = ++resolve_revision_;
    Transition(from.res.Get(), from.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    Transition(to.res.Get(), to.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = Rtv(to.view);
    L().cl->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    float dw = (dst.x2 - dst.x1) * scale_;
    float dh = (dst.y2 - dst.y1) * scale_;
    D3D12_VIEWPORT vp{dst.x1 * scale_, dst.y1 * scale_, dw, dh, 0, 1};
    D3D12_RECT sc{0, 0, LONG(std::ceil(to.width * scale_)), LONG(std::ceil(to.height * scale_))};
    L().cl->RSSetViewports(1, &vp);
    L().cl->RSSetScissorRects(1, &sc);
    float w = float(from.width);
    float h = float(from.height);
    float uv[4] = {src.x1 / w, src.y1 / h, (src.x2 - src.x1) / w, (src.y2 - src.y1) / h};
    Blit(from.res.Get(), from.format, uv, false, true, 1, 1, to.format);
}

// a lock: resolves to the texture are read back from now on, when the host holds its texels as the guest's bytes
void D3D12Backend::LatchCpuRead(const uint32_t fetch[6]) {
    xenos::TextureFetch t = xenos::DecodeTextureFetch(fetch);
    const xenos::FormatInfo& fi = xenos::Info(t.format);
    bool same_bytes = fi.block == 1 && fi.convert == xenos::Convert::None && fi.host_bytes == fi.bytes;
    if (!t.base || t.mip_min || t.dimension != xenos::Dimension::D2 || !same_bytes) return;
    std::memcpy(cpu_reads_[t.base].fetch, fetch, sizeof(CpuRead::fetch));
}

// a resolve the CPU reads: its host texels into the next readback slot, unless the GPU is a whole ring behind
void D3D12Backend::ReadBackResolve(CpuRead& read, Resolved& from) {
    uint32_t slot = read.next;
    xenos::TextureFetch t = xenos::DecodeTextureFetch(read.fetch);
    // another texture took the address
    if (read.fence[slot] || !from.res || xenos::Info(t.format).host != from.format) return;
    D3D12_RESOURCE_DESC rd = from.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 bytes = 0;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &bytes);
    ReadbackCopy copy;
    if (!PrepareReadbackCopy(t, from.scale,
            {fp.Footprint.Width, fp.Footprint.Height, fp.Footprint.RowPitch, fp.Offset, bytes}, copy)) {
        if (diag::Perf() && !read.rejected) {
            read.rejected = true;
            static uint32_t logged = 0;
            if (logged++ < 64)
                LOGR("cpu-read rejected extent: base=%08X guest=%ux%u host=%ux%u scale=%.3f",
                     t.base, t.width, t.height, fp.Footprint.Width, fp.Footprint.Height, from.scale);
        }
        return;
    }
    ComPtr<ID3D12Resource>& buffer = read.buffer[slot];
    if (buffer && buffer->GetDesc().Width < bytes) Release(std::move(buffer));
    if (!buffer) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
        HRESULT hr = dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&buffer));
        if (FAILED(hr)) return;
    }
    Transition(from.res.Get(), from.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION to{buffer.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    to.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION texels{from.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    L().cl->CopyTextureRegion(&to, 0, 0, 0, &texels, nullptr);
    read.fence[slot] = fence_value_ + 1;
    read.copy[slot] = copy;
    read.next = (slot + 1) % kReadSlots;
    if (diag::Perf() && !read.traced) {
        read.traced = true;
        static uint32_t logged = 0;
        if (logged++ < 64)
            LOGR("cpu-read resolve: base=%08X guest=%ux%u host=%llux%u scale=%.3f format=%u tiled=%u",
                 t.base, t.width, t.height, static_cast<unsigned long long>(rd.Width), rd.Height,
                 from.scale, uint32_t(t.format), uint32_t(t.tiled));
    }
}

// a host copy at scale into guest memory as the texture lays it out, each title texel the host texel at its centre
uint64_t WriteTexels(const uint8_t* p, const ReadbackCopy& copy) {
    const auto& t = copy.texture;
    const auto& l = copy.level;
    uint8_t* memory = const_cast<uint8_t*>(Guest(l.address));
    WriteReadbackTexels(memory, p + copy.offset, copy.row_pitch, copy.scale, t, l);
    return uint64_t(std::min(t.width, l.pitch_blocks)) * std::min(t.height, l.rows_blocks);
}

// copies the GPU finished, oldest first per texture
void D3D12Backend::LandCpuReads() {
    const bool measure = diag::Perf();
    const auto start = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t done = fence_->GetCompletedValue();
    for (auto& [base, read] : cpu_reads_) {
        for (uint32_t i = 0; i < kReadSlots; i++) {
            uint32_t slot = (read.next + i) % kReadSlots;
            if (!read.fence[slot] || read.fence[slot] > done) continue;
            read.fence[slot] = 0;
            uint8_t* p = nullptr;
            if (FAILED(read.buffer[slot]->Map(0, nullptr, reinterpret_cast<void**>(&p)))) continue;
            const uint64_t texels = WriteTexels(p, read.copy[slot]);
            D3D12_RANGE none{0, 0};
            read.buffer[slot]->Unmap(0, &none);
            if (measure) {
                ++g_perf.readbacks;
                g_perf.readback_texels += texels;
            }
        }
    }
    if (measure)
        g_perf.readback_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

void D3D12Backend::ResolvePair(const State& s, const ResolveArgs& depth, const ResolveArgs& color) {
    // Full-screen world only. Captures and CPU-visible copies require the original per-resolve hooks.
    auto separate = [&] {
        if (pair_world_resolves_ && !cap_ && ++separate_resolves_ <= 3)
            LOGR("D3D12: separate world resolves %ux%u frame=%llu", color.dst_pitch, color.dst_height,
                 (unsigned long long)presents_);
        Backend::ResolvePair(s, depth, color);
    };
    if (!pair_world_resolves_ || cap_ || ext_ || layered_recording_ || !CanPairWorldResolves(depth, color, s.predicated) ||
        depth.dst_format != uint32_t(xenos::TexFormat::k_24_8_FLOAT) || color.dst_format != uint32_t(xenos::TexFormat::k_8_8_8_8) ||
        cpu_reads_.contains(depth.dst_base) || cpu_reads_.contains(color.dst_base)) return separate();

    const uint32_t h = std::max<uint32_t>(TargetHeight(s), color.dst_height);
    auto* ds = DepthTarget(s, h);
    auto* rt = ColorTarget(s, 0, h);
    if (!ds || !rt || ds->samples != rt->samples || ds->scale != scale_ || rt->scale != scale_ ||
        ds->width < depth.dst_pitch || rt->width < color.dst_pitch || ds->range != 1 || rt->range != 1)
        return separate();
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Resolve);
    ApplySpanClear(*ds);
    ApplySpanClear(*rt);
    auto& z = EnsureResolved(WorldResolveKey(depth.dst_base, ds->key), DXGI_FORMAT_R32_FLOAT,
                             depth.dst_pitch, depth.dst_height, 1, scale_);
    auto& dst = EnsureResolved(WorldResolveKey(color.dst_base, rt->key), DXGI_FORMAT_R8G8B8A8_UNORM,
                              color.dst_pitch, color.dst_height, 1, scale_);
    if (!z.res || !dst.res || !CopyResolve(*rt, dst, color, ds, &z)) return separate();
    z.copied = dst.copied = -1;
    g_perf.resolves += 2;
    if (++paired_resolves_ <= 3 || paired_resolves_ % 900 == 0)
        LOGR("D3D12: paired world resolves #%llu %ux%u samples=%u frame=%llu separate=%llu",
             (unsigned long long)paired_resolves_, color.dst_pitch, color.dst_height, rt->samples,
             (unsigned long long)presents_, (unsigned long long)separate_resolves_);
}

bool D3D12Backend::CopyResolve(Target& src, Resolved& dst, const ResolveArgs& r, Target* depth, Resolved* z) {
    bool ms = src.samples > 1;
    ID3D12PipelineState* pso = EnsureResolvePipeline(dst.format, ms, false, false, depth != nullptr);
    if (!pso) return false;
    uint32_t views = AllocViews(kPsTextures);
    const uint32_t count = depth ? 2 : 1;
    NullViews(views + count, kPsTextures - count);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = src.depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : ReadFormat(src);
    v.ViewDimension = ms ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (r.swap && !src.depth) v.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0, 3);
    if (!ms) v.Texture2D.MipLevels = 1;
    Transition(src.res.Get(), src.state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(src.res.Get(), &v, ViewCpu(views));
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (depth) {
        v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        Transition(depth->res.Get(), depth->state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
        dev_->CreateShaderResourceView(depth->res.Get(), &v, ViewCpu(views + 1));
        Transition(z->res.Get(), z->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    // source in its own host pixels; destination in whole host pixels by HostRect's rule, so tiled resolves meet
    const auto blit = ScaleResolveBlit(r, src.scale, dst.scale);
    const auto& to = blit.destination;
    float bias = src.depth ? 1.0f : std::exp2(float(r.exp_bias));
    float cb[8] = {blit.source_x, blit.source_y, blit.source_width, blit.source_height,
                   float(src.samples), src.depth ? 1.0f : 0.0f, 0, bias};
    D3D12_GPU_VIRTUAL_ADDRESS addr = UploadConstants(cb, sizeof(cb));
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2] = {Rtv(dst.view), z ? Rtv(z->view) : D3D12_CPU_DESCRIPTOR_HANDLE{}};
    if (dst.faces > 1) {
        D3D12_RENDER_TARGET_VIEW_DESC face{};
        face.Format = dst.format;
        face.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        face.Texture2DArray.FirstArraySlice = r.dst_face;
        face.Texture2DArray.ArraySize = 1;
        dev_->CreateRenderTargetView(dst.res.Get(), &face, rtvs[0]);
    }
    L().cl->OMSetRenderTargets(count, rtvs, FALSE, nullptr);
    D3D12_VIEWPORT vp{float(to.x1), float(to.y1), float(to.x2 - to.x1), float(to.y2 - to.y1), 0, 1};
    D3D12_RECT sc{0, 0, LONG(std::ceil(dst.width * dst.scale)), LONG(std::ceil(dst.height * dst.scale))};
    L().cl->RSSetViewports(1, &vp);
    L().cl->RSSetScissorRects(1, &sc);
    L().cl->SetPipelineState(pso);
    L().cl->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    L().cl->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    L().cl->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    L().cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    L().cl->DrawInstanced(4, 1, 0, 0);
    if (z) z->revision = ++resolve_revision_;
    dst.revision = ++resolve_revision_;
    Unbind();
    return true;
}

// Present

void D3D12Backend::ResizeSwap() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    GetClientRect(hwnd, &rc);
    uint32_t w = std::max<LONG>(rc.right - rc.left, 1);
    uint32_t h = std::max<LONG>(rc.bottom - rc.top, 1);
    if (w == swap_w_ && h == swap_h_) return;
    Submit(true);
    for (auto& b : bb_) b.Reset();
    swap_->ResizeBuffers(kFrames, w, h, kSwapFormat, tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
    for (int i = 0; i < kFrames; i++) {
        swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
        dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Rtv(kRtvCount + i));
    }
    swap_w_ = w;
    swap_h_ = h;
}

void D3D12Backend::BlitToSwap(ID3D12Resource* src, D3D12_RESOURCE_STATES& state, DXGI_FORMAT fmt, UINT mapping,
                              uint32_t w, uint32_t h) {
    ID3D12PipelineState* pso = EnsureResolvePipeline(kSwapFormat, false, true, true);
    if (!pso) return;
    uint32_t views = AllocViews(kPsTextures);
    NullViews(views + 1, kPsTextures - 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = fmt;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = mapping;
    v.Texture2D.MipLevels = 1;
    Transition(src, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(src, &v, ViewCpu(views));
    struct DisplayConstants { float rect[4], opts[4]; GammaConstants gamma; };
    DisplayConstants cb{{0, 0, float(w), float(h)}, {1, 0, 0, 0}, gamma_};
    D3D12_GPU_VIRTUAL_ADDRESS addr = UploadConstants(&cb, sizeof(cb));
    D3D12_RECT sc{0, 0, LONG(swap_w_), LONG(swap_h_)};
    const auto frame = presentation_.Frame(float(swap_w_), float(swap_h_), sc);
    D3D12_VIEWPORT vp{frame.x, frame.y, frame.width, frame.height, 0, 1};
    L().cl->RSSetViewports(1, &vp);
    L().cl->RSSetScissorRects(1, &sc);
    L().cl->SetPipelineState(pso);
    L().cl->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    L().cl->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    L().cl->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    L().cl->SetGraphicsRootDescriptorTable(kRootPsSamplers, LinearSamplers());
    L().cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    L().cl->DrawInstanced(4, 1, 0, 0);
    Unbind();
}

uint64_t D3D12Backend::MakeUiTexture(uint32_t width, uint32_t height, const uint8_t* rgba) {
    if (!rgba || !width || !height || width > 4096 || height > 4096) return 0;
    const uint64_t bytes = uint64_t(width) * height * 4;
    if (bytes > kUiTextureBudget - ui_texture_bytes_ ||
        (ui_free_slots_.empty() && ui_next_slot_ == kUiTextures)) return 0;
    const auto desc = TextureDesc(DXGI_FORMAT_R8G8B8A8_UNORM, width, height);
    D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_DEFAULT};
    ComPtr<ID3D12Resource> texture, upload;
    if (FAILED(dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
        D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&texture)))) return 0;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    uint64_t upload_bytes = 0;
    dev_->GetCopyableFootprints(&desc, 0, 1, 0, &footprint, nullptr, nullptr, &upload_bytes);
    const auto buffer = BufferDesc(upload_bytes);
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    if (FAILED(dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) return 0;
    uint8_t* mapped = nullptr;
    const D3D12_RANGE no_read{0, 0};
    if (FAILED(upload->Map(0, &no_read, reinterpret_cast<void**>(&mapped)))) return 0;
    for (uint32_t y = 0; y < height; ++y)
        std::memcpy(mapped + footprint.Offset + size_t(y) * footprint.Footprint.RowPitch,
                    rgba + size_t(y) * width * 4, size_t(width) * 4);
    upload->Unmap(0, nullptr);

    const uint32_t slot = ui_free_slots_.empty() ? ui_next_slot_ : ui_free_slots_.back();
    auto cpu = ui_heap_->GetCPUDescriptorHandleForHeapStart();
    auto gpu = ui_heap_->GetGPUDescriptorHandleForHeapStart();
    const auto increment = dev_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    cpu.ptr += size_t(slot) * increment;
    gpu.ptr += uint64_t(slot) * increment;
    // Keep both resources alive before recording any commands that use them.
    CurrentFrame().garbage.push_back(upload);
    ui_textures_.emplace(gpu.ptr, UiTexture{texture, slot, bytes});
    if (ui_free_slots_.empty()) ++ui_next_slot_;
    else ui_free_slots_.pop_back();
    ui_texture_bytes_ += bytes;

    D3D12_TEXTURE_COPY_LOCATION from{}, to{};
    from.pResource = upload.Get();
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint = footprint;
    to.pResource = texture.Get();
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    L().cl->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    auto state = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(texture.Get(), state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    D3D12_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = desc.Format;
    view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    view.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(texture.Get(), &view, cpu);
    return gpu.ptr;
}

void D3D12Backend::RetireUiTextures() {
    for (const uint64_t texture : ui_delete_) {
        const auto found = ui_textures_.find(texture);
        if (found == ui_textures_.end()) continue;
        CurrentFrame().garbage.push_back(std::move(found->second.resource));
        CurrentFrame().retired_ui_slots.push_back(found->second.slot);
        ui_texture_bytes_ -= found->second.bytes;
        ui_textures_.erase(found);
    }
    ui_delete_.clear();
}

void D3D12Backend::RecycleUiSlots(Frame& frame) {
    // An in-flight list may still use the old descriptor until this frame's fence passes.
    if (frame.retired_ui_slots.empty()) return;
    ui_free_slots_.insert(ui_free_slots_.end(), frame.retired_ui_slots.begin(), frame.retired_ui_slots.end());
    frame.retired_ui_slots.clear();
}

void D3D12Backend::RenderUi() {
    std::lock_guard lock(app::UiLock());
    BeginUiTextures(*this);
    RetireUiTextures();
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    EndUiTextures(ImGui::GetDrawData());
    ID3D12DescriptorHeap* uh[] = {ui_heap_.Get()};
    L().cl->SetDescriptorHeaps(1, uh);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), L().cl.Get());
}

// the frame and the UI into the back buffer, then shown
void D3D12Backend::ShowFrame(const xenos::TextureFetch& t) {
    auto timing = serial_timing_.Measure(L().cl.Get(), SerialTiming::Kind::Display);
    uint32_t bi = swap_->GetCurrentBackBufferIndex();
    D3D12_RESOURCE_STATES bs = D3D12_RESOURCE_STATE_PRESENT;
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(kRtvCount + bi);
    float black[4] = {0, 0, 0, 1};
    L().cl->ClearRenderTargetView(rh, black, 0, nullptr);
    L().cl->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    auto resolved = resolved_.find(ResolvedKey(t.base, 0));
    if (resolved != resolved_.end()) {
        Resolved& r = resolved->second;
        BlitToSwap(r.res.Get(), r.state, r.format, ComponentMapping(t), uint32_t(std::ceil(r.width * r.scale)),
                   uint32_t(std::ceil(r.height * r.scale)));
    } else if (Texture* tex = EnsureTexture(t)) {
        BlitToSwap(tex->res.Get(), tex->state, tex->format, ComponentMapping(t), t.width, t.height);
    }
    if (ext_) ext_->Presenting(*this);
    RenderUi();
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
    timing.Finish();
    EndGpuTiming();
    batch_timing_.End(L().cl.Get(), fence_value_ + 1);
    serial_timing_.End(L().cl.Get(), fence_value_ + 1);
    Submit(false);
    bool vsync = app::Get().vsync;
    const bool measure = diag::Perf();
    const auto present_began = measure ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool spike = hitch::enabled && hitches_.Boundary();
    HRESULT hr = swap_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (measure) diag::dxgi_present.Add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - present_began).count()));
    if (hitch::enabled && hitches_.prior.at) {
        const auto& h = hitches_;
        const auto swap = hitch::Now() - h.prior.at;
        if (const auto& c = h.cadence; c.Ready()) {
            LOGR("Hitch cadence frame=%llu driver=%u samples=%u fps=%.2f max_ms=%.3f over25=%u "
                 "idle_ms=%.3f record_ms=%.3f join_ms=%.3f gpu_wait_ms=%.3f swap_ms=%.3f pace_ms=%.3f "
                 "vsync=%u cap_setting=%u render_percent=%u msaa_setting=%u",
                 (unsigned long long)(frame_ + 1), unsigned((h.prior.epoch & 2) != 0), c.samples, c.Fps(),
                 hitch::Ms(c.longest), c.over25, c.Mean(hitch::Idle), c.Mean(hitch::Record), c.Mean(hitch::Join),
                 c.Mean(hitch::GpuFence), hitch::Ms(c.swaps) / c.samples, c.Mean(hitch::Pace),
                 unsigned(vsync), app::Get().fps_cap, app::Get().render_percent, app::Get().msaa);
        }
        if (spike) {
            auto& slot = gpu_timing_[frame_ % kFrames];
            const bool pending = !gpu_timing_failed_ && slot.fence && slot.fence == fence_value_;
            if (pending) slot.hitch_frame = frame_ + 1;
            LOGR("Hitch frame=%llu driver=%u interval_ms=%.3f issued_ms=%.3f backlog_ms=%.3f "
                 "idle_ms=%.3f record_ms=%.3f join_ms=%.3f gpu_wait_ms=%.3f previous_swap_ms=%.3f "
                 "guest_queue_ms=%.3f pace_ms=%.3f detach_ms=%.3f readers_ms=%.3f read_ms=%.3f gpu_pending=%u",
                 (unsigned long long)(frame_ + 1), unsigned((h.prior.epoch & 2) != 0),
                 hitch::Ms(h.interval), hitch::Ms(h.issue_interval), hitch::Ms(h.backlog),
                 h.Time(hitch::Idle), h.Time(hitch::Record), h.Time(hitch::Join), h.Time(hitch::GpuFence),
                 hitch::Ms(h.last_swap), h.Time(hitch::GuestQueue), h.Time(hitch::Pace), h.Time(hitch::Detach),
                 h.Time(hitch::WaitReaders), h.Time(hitch::Read), unsigned(pending));
        }
        hitches_.last_swap = swap;
    }
    if (FAILED(hr) && !std::exchange(present_failed_, true)) {
        uint32_t why = uint32_t(dev_->GetDeviceRemovedReason());
        LOGE("D3D12: present failed %08X, device removed for %08X", uint32_t(hr), why);
    }
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) lost_ = true;
}

// All workers have joined before the owner advances the comparison or surveys their raw resource bindings.
// Both ExecuteCommandLists sites call this on the owner with no workers recording.
void D3D12Backend::JoinLifetime() {
    std::array<SparseLifetimeLane*, kLanes> events{};
    for (size_t i = 0; i < events.size(); ++i) events[i] = &lifetime_->events[i];
    lifetime_->tracker.Join(events, lifetime_->births);
}

void D3D12Backend::AdvanceLifetime(bool begin) {
    if (begin) {
        lifetime_.reset(new (std::nothrow) LifetimeRecording{});
        if (!lifetime_) { LOGR("sparse lifetime aborted reason=allocation"); return; }
        lifetime_->first_present = presents_ + 1;
        for (size_t i = 0; i < lanes_.size(); ++i) {
            lanes_[i]->lifetime_lane = i;
            lanes_[i]->lifetime_events = &lifetime_->events[i];
        }
        LOGR("sparse lifetime begin first_present=%llu follow_presents=%u pid=%lu",
             (unsigned long long)lifetime_->first_present, 3u * kFrames, GetCurrentProcessId());
        return;
    }
    if (!lifetime_) return;
    if (presents_ == lifetime_->first_present) {
        lifetime_->tracker.Seal();
        lifetime_->births = false;
    }
    if (presents_ < lifetime_->first_present + 3 * kFrames) return;
    const auto r = lifetime_->tracker.GetReport();
    uint64_t hits = 0, resolved = 0, exact = 0, bucket = 0, broad = 0, replays = 0;
    for (size_t i = 0; i < lanes_.size(); ++i) {
        hits += lifetime_->whole_hits[i];
        resolved += lifetime_->reported_hits[i];
        exact += lifetime_->exact_reads[i];
        bucket += lifetime_->bucket_reads[i];
        broad += lifetime_->broad_reads[i];
        replays += lifetime_->exact_replays[i];
        lanes_[i]->lifetime_events = nullptr;
    }
    LOGR("sparse lifetime end first_present=%llu last_present=%llu complete=%u retirements=%llu whole_hits=%llu "
         "resolved_hits=%llu eligible_blocks=%llu sampled_blocks=%llu cohort_blocks=%llu unbounded_cohort_blocks=%llu "
         "uncertified_blocks=%llu overwritten_blocks=%llu overwritten_bytes=%llu partial_overwrite_blocks=%llu "
         "possible_bounded_bytes=%llu possible_unbounded_bytes=%llu inflight_possible_bytes=%llu "
         "superseded_bytes=%llu destroyed_bytes=%llu right_censored_bytes=%llu dense_overwritten_blocks=%llu "
         "dense_overwritten_bytes=%llu eligible_miss_ranges=%llu eligible_miss_bytes=%llu scanned_ranges=%llu "
         "scanned_miss_bytes=%llu limit_excluded_bytes=%llu budget_excluded_bytes=%llu invalid_bytes=%llu "
         "computed_bytes=%llu unsupported_bytes=%llu unknown_metadata_bytes=%llu unknown_address_bytes=%llu "
         "generic_exact_draws=%llu generic_bucket_draws=%llu generic_broad_draws=%llu generic_indexed_replays=%llu",
         (unsigned long long)lifetime_->first_present, (unsigned long long)presents_, unsigned(r.complete),
         lifetime_->retirements, hits, resolved, r.eligible_blocks, r.sampled_blocks, r.cohort_blocks,
         r.unbounded_cohort_blocks, r.uncertified_blocks, r.overwritten_blocks, r.overwritten_bytes, r.partial_overwrite_blocks,
         r.possible_bounded_bytes, r.possible_unbounded_bytes, r.inflight_possible_bytes, r.superseded_bytes,
         r.destroyed_bytes, r.right_censored_bytes, r.dense_overwritten_blocks, r.dense_overwritten_bytes,
         r.eligible_miss_ranges, r.eligible_miss_bytes, r.scanned_ranges, r.scanned_miss_bytes,
         r.limit_excluded_bytes, r.budget_excluded_bytes, r.invalid_bytes, r.computed_bytes, r.unsupported_bytes,
         r.unknown_metadata_bytes, r.unknown_address_bytes, exact, bucket, broad, replays);
    lifetime_.reset();
}

// Replay only immutable, directly submitted indices through the same conversion as UploadDirectIndices.
// For a whole-draw hit the original IB and fetch constants have been validated against the same draw key.
enum class IndexedReach { Fallback, Exact, Bucketed, Metadata, Address };
IndexedReach RecordIndexedReach(SparseLifetimeLane& trace, const void* resource, uint64_t size,
    const DrawArgs& a, uint32_t min, uint32_t max, bool native16, bool restart, const D3D12_INDEX_BUFFER_VIEW& view,
    std::span<const VertexFetchConstant> constants) {
    constexpr size_t kWork = 2048, kRuns = 32;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    if (!a.snapshot || a.fenced || !a.indices || !a.count || a.count > kWork ||
        constants.empty() || constants.size() > kWork / a.count || !DirectTopology(a.prim, topology)) return IndexedReach::Fallback;
    if (view.Format != (native16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT) ||
        view.SizeInBytes != uint64_t(a.count) * (native16 ? 2u : 4u) || !view.BufferLocation ||
        (native16 && a.index32)) return IndexedReach::Metadata;
    std::array<uint32_t, kWork> ids, addresses;
    IndexRange actual = a.index32 ? CopyIndices32(a.indices, a.count, xenos::Endian(a.index_endian), ids.data()) :
        CopyIndices16(a.indices, a.count, a.index_endian == uint32_t(xenos::Endian::Swap8In16), ids.data());
    if (actual.min != min || actual.max != max) return IndexedReach::Metadata;
    size_t used = 0;
    for (uint32_t i = 0; i < a.count; ++i) {
        // CopyIndices16 widens the restart marker to all ones. Truncate back to the actual IA element width.
        const uint32_t host = native16 ? uint16_t(ids[i]) : ids[i];
        if (restart && host == (native16 ? 0xffffu : UINT32_MAX)) continue;
        const int64_t id = int64_t(std::bit_cast<int32_t>(host)) + a.base_vertex;
        if (id < -(1 << 23) || id >= (1 << 23)) return IndexedReach::Address;
        for (const auto& c : constants) {
            if ((c.address | c.stride) & 3) return IndexedReach::Address;
            const uint32_t at = c.address + uint32_t(std::max<int64_t>(0, id)) * c.stride;
            if (at > UINT32_MAX - 12) return IndexedReach::Address;
            if (at < size) addresses[used++] = at;
        }
    }
    std::sort(addresses.begin(), addresses.begin() + used);
    struct Range { uint64_t lo, hi; };
    std::array<Range, kRuns> spans;
    for (bool bucketed : {false, true}) {
        size_t n = 0;
        for (size_t i = 0; i < used; ++i) {
            const uint64_t at = addresses[i];
            const uint64_t lo = bucketed ? at & ~uint64_t(255) : at;
            const uint64_t hi = std::min(size, bucketed ? (at + 16 + 255) & ~uint64_t(255) : at + 16);
            if (n && lo <= spans[n - 1].hi) spans[n - 1].hi = std::max(spans[n - 1].hi, hi);
            else if (n < kRuns) spans[n++] = {lo, hi};
            else { ++n; break; }
        }
        if (n > kRuns || !trace.HasIndexedRoom(n)) continue;
        for (size_t i = 0; i < n; ++i) trace.ReadRange(resource, spans[i].lo, spans[i].hi - spans[i].lo);
        return bucketed ? IndexedReach::Bucketed : IndexedReach::Exact;
    }
    return IndexedReach::Fallback;
}

void D3D12Backend::LifetimeVertexRead(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max,
                                     bool native16, bool restart, const DrawUpload* reuse) {
    Lane& lane = L();
    auto& trace = *lane.lifetime_events;
    auto* resource = lane.vertex_chunk;
    if (reuse) ++lifetime_->whole_hits[lane.lifetime_lane];
    if (ext_ || cap_ || layered_recording_ || vs.unknown || vs.memexport ||
        (!vs.fetches.empty() && !vs.straight_vertex_flow)) { trace.UnsupportedRead(resource); return; }
    if (vs.fetch_anywhere || std::any_of(vs.fetches.begin(), vs.fetches.end(), [](const auto& f) { return f.anywhere; })) {
        trace.ReadAll(resource); return;
    }
    if (vs.fetches.empty()) return;
    if (!resource || !lane.vertex_size || lane.vertex_size > (uint64_t(1) << 32)) { trace.UnknownRead(resource); return; }
    std::span<const VertexFetchConstant> constants = lane.stream_consts;
    if (reuse) {
        // FindDrawUpload only returns an element of the immutable, joined publication table.
        const auto& saved = lifetime_->published[reuse - draw_uploads_.data()];
        if (saved.generation != reuse->generation || saved.count > saved.kLimit) { trace.UnknownRead(resource); return; }
        constants = std::span(saved.data).first(saved.count);
    } else if (!lane.stream_upload_valid) { trace.UnknownRead(resource); return; }
    if (constants.size() != vs.fetches.size() || min > max) { trace.UnknownRead(resource); return; }
    if (max >= (1u << 23) ||
        int64_t(max) + a.base_vertex >= (1 << 23) || int64_t(a.base_vertex) < -(1 << 23)) {
        trace.UnknownAddress(resource); return;
    }
    if (reuse) ++lifetime_->reported_hits[lane.lifetime_lane];
    const int64_t low = int64_t(min) + a.base_vertex;
    const int64_t high = int64_t(max) + a.base_vertex;
    // Keep guest vertex IDs intact. Two raw 16-byte loads at offsets 0 and 12 stay in one 28-byte record.
    if (low >= 0 && constants.size() == 2 && constants[0].stride == 28 && constants[1].stride == 28 &&
        constants[1].address == uint32_t(constants[0].address + 12)) {
        const uint64_t first = uint64_t(low) * 28, end = uint64_t(high + 1) * 28;
        const uint64_t offset = uint32_t(constants[0].address + uint32_t(first));
        if (offset <= lane.vertex_size && end - first <= lane.vertex_size - offset &&
            SparseUploadProbe::Eligible(a, vs, min, max, first, end, native16)) {
            auto read = [&](uint64_t at, uint64_t bytes) { trace.ReadRange(resource, at, bytes); };
            if (SparseUploadProbe::VisitMarked(a, min, max, first, end, offset, read).valid) return;
        }
    }
    const auto exact = RecordIndexedReach(trace, resource, lane.vertex_size, a, min, max, native16, restart, lane.index_view, constants);
    if (exact == IndexedReach::Metadata) { trace.UnknownRead(resource); return; }
    if (exact == IndexedReach::Address) { trace.UnknownAddress(resource); return; }
    if (exact != IndexedReach::Fallback) {
        if (exact == IndexedReach::Exact) ++lifetime_->exact_reads[lane.lifetime_lane];
        else ++lifetime_->bucket_reads[lane.lifetime_lane];
        if (reuse) ++lifetime_->exact_replays[lane.lifetime_lane];
        return;
    }
    ++lifetime_->broad_reads[lane.lifetime_lane];
    auto read = [&](const VertexFetchConstant& c, int64_t low_id, int64_t high_id) {
        // VertexFetch computes the base in uint32_t, including a possible rebased negative address.
        if ((c.address | c.stride) & 3) return false;
        const uint64_t lo = uint64_t(std::max<int64_t>(0, low_id)), hi = uint64_t(std::max<int64_t>(0, high_id));
        const uint64_t at = uint32_t(c.address + lo * c.stride);
        const uint64_t bytes = (hi - lo) * c.stride + 16;
        if (bytes > (uint64_t(1) << 32) - at) return false;
        if (at < lane.vertex_size) trace.ReadRange(resource, at, std::min(bytes, lane.vertex_size - at));
        return true;
    };
    const uint64_t nonindexed_end = uint64_t(a.start) + a.count;
    if (!a.indices && nonindexed_end > (uint64_t(1) << 32)) { trace.UnknownAddress(resource); return; }
    // A 16-bit source is widened with its all-ones marker converted to UINT32_MAX.
    // Native restart removes that marker before VS invocation. An owned non-restart
    // index list can cheaply rule out a sentinel; borrowed or large lists stay conservative.
    bool minus_one = a.indices ? !native16 : nonindexed_end > UINT32_MAX;
    bool index_65535 = a.indices ? a.index32 : (a.start <= 0xffff && nonindexed_end > 0xffff);
    if (minus_one && a.indices && !a.index32 && a.snapshot && !a.fenced && a.count <= SparseUploadProbe::kMaxIndices) {
        minus_one = false;
        for (uint32_t i = 0; i < a.count && !minus_one; ++i) {
            uint16_t index;
            std::memcpy(&index, a.indices + 2 * size_t(i), sizeof(index));
            minus_one = index == 0xffff;
        }
    }
    for (const auto& c : constants) {
        if (!read(c, low, high)) { trace.UnknownAddress(resource); return; }
        const int64_t sentinel = int64_t(a.base_vertex) + 0xffff;
        if ((index_65535 && (sentinel >= (1 << 23) || !read(c, sentinel, sentinel))) ||
            (minus_one && !read(c, int64_t(a.base_vertex) - 1, int64_t(a.base_vertex) - 1))) {
            trace.UnknownAddress(resource); return;
        }
    }
}

void D3D12Backend::AdvanceSparseWrites(bool survey_request, bool stop_request) {
    const bool completed = bool(sparse_survey_);
    if (completed) {
        ReportSparseWrites("sparse write survey", sparse_survey_->writes, presents_, 1, true);
        sparse_survey_->FinishObserverSegment();
        for (size_t i = 0; i < lanes_.size(); ++i) {
            lanes_[i]->sparse_writes = nullptr;
            lanes_[i]->sparse_observers = nullptr;
        }
        const auto& s = sparse_survey_->totals;
        LOGR("sparse write observers present=%llu complete=%u overflow=%u interrupted=%u binds=%llu unbounded_binds=%llu "
             "candidate_resources=%llu unbounded_resources=%llu hole_bytes=%llu on_unbounded_bytes=%llu without_unbounded_bytes=%llu segments=%u",
             (unsigned long long)presents_, unsigned(s.complete), unsigned(s.overflow), unsigned(s.interrupted),
             (unsigned long long)s.binds, (unsigned long long)s.unbounded_binds, (unsigned long long)s.candidate_resources,
             (unsigned long long)s.unbounded_resources, (unsigned long long)s.hole_bytes,
             (unsigned long long)s.on_unbounded_bytes, (unsigned long long)s.without_unbounded_bytes, sparse_survey_->segments);
        sparse_survey_.reset();
    }
    for (size_t i = 1; i < lanes_.size(); ++i) {
        auto& lane = (*sparse_writes_)[i];
        lane.visits = lane.blocks = 0;
        lane.draw_ordinal = uint32_t((presents_ + i) & 3);
    }
    if (presents_ % 60 == 0) {
        const bool on = !compare_sparse_writes_ || ((presents_ - 1) / 240) % 2 != 0;
        ReportSparseWrites("sparse write elision", *sparse_writes_, presents_, 60, on);
    }
    if (survey_request) {
        sparse_survey_.reset(new (std::nothrow) SparseWriteSurvey{});
        if (sparse_survey_) {
            for (size_t i = 0; i < lanes_.size(); ++i) {
                lanes_[i]->sparse_observers = &sparse_survey_->observers[i];
                if (!i) continue;
                sparse_survey_->writes[i].full_survey = true;
                lanes_[i]->sparse_writes = &sparse_survey_->writes[i];
            }
            LOGR("Sparse write survey armed next_present=%llu", (unsigned long long)(presents_ + 1));
            return;
        }
        LOGR("Sparse write survey unavailable: allocation failed");
    }
    if (stop_request) {
        for (auto& lane : lanes_) lane->sparse_writes = nullptr;
        sparse_writes_.reset();
        compare_sparse_writes_ = false;
        LOGR("Sparse write elision stopped at present=%llu", (unsigned long long)presents_);
    } else if (completed || presents_ % 240 == 0) {
        const bool next_on = !compare_sparse_writes_ || (presents_ / 240) % 2 != 0;
        for (size_t i = 1; i < lanes_.size(); ++i)
            lanes_[i]->sparse_writes = next_on ? &(*sparse_writes_)[i] : nullptr;
    }
}

void D3D12Backend::Present(const uint32_t front[6]) {
    texture_sharpness_ = TextureSharpness();
    xenos::TextureFetch t = xenos::DecodeTextureFetch(front);
    const auto saved_draws = std::exchange(layered_submissions_saved_, 0);
    if (cap_) {
        FinishCapture(t);
    } else if (g_capture.exchange(false)) {
        const char* shared = std::getenv("XEX_CAPTURE_SHARED_PRESENT");
        const char* screen = std::getenv("XEX_CAPTURE_PRESENT_ONLY");
        if (screen && std::strcmp(screen, "1") == 0) {
            auto root = diag::CaptureDir();
            if (root.empty()) root = app::ExeDir() / "captures";
            cap_dir_ = root / ("frame_" + std::to_string(presents_));
            std::error_code error;
            std::filesystem::create_directories(cap_dir_, error);
            if (!error) SavePresentedFrame(t);
            if (error || !std::filesystem::exists(cap_dir_ / "present.bmp", error))
                LOGE("Presented frame capture failed");
        } else if (layered_device_ && shared && std::strcmp(shared, "1") == 0) capture_shared_present_ = true;
        else StartCapture();
    }
    if (capture_shared_present_ && saved_draws) {
        capture_shared_present_ = false;
        auto root = diag::CaptureDir();
        if (root.empty()) root = app::ExeDir() / "captures";
        cap_dir_ = root / ("shared_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(presents_));
        std::error_code error;
        if (std::filesystem::create_directories(cap_dir_, error)) {
            SavePresentedFrame(t);
            if (std::filesystem::exists(cap_dir_ / "present.bmp", error))
                LOGR("Shared depth/normal captured frame=%llu saved_draws=%llu path=%ls",
                     (unsigned long long)presents_, (unsigned long long)saved_draws, cap_dir_.c_str());
            else LOGE("Shared depth/normal capture missing the presented frame");
        } else LOGE("Shared depth/normal capture directory unavailable");
    }
    if (layered_device_ && diag::Perf()) {
        shared_active_frames_ += saved_draws != 0;
        shared_window_draws_ += saved_draws;
        if ((presents_ + 1) % 120 == 0) {
            LOGR("Shared depth/normal present=%llu frames=120 active=%u saved_draws=%llu",
                 (unsigned long long)presents_, shared_active_frames_, (unsigned long long)shared_window_draws_);
            ReportLayeredWork();
            shared_active_frames_ = 0;
            shared_window_draws_ = 0;
        }
    }
    ResizeSwap();
    ShowFrame(t);
    // This work delays retirement of the displayed frame and the next Present entry.
    // Use the gameplay epoch sampled at the DXGI boundary. No clocks in ordinary play.
    const uint64_t post_epoch = hitch::enabled ? hitches_.prior.epoch : 0;
    const auto post_stamp = [post_epoch] { return (post_epoch & 1) ? hitch::Now() : uint64_t{0}; };
    const auto post_start = post_stamp();
    latency::Submitted(latency_fence_, CurrentFrame().fence);
    const auto post_latency = post_stamp();

    if (ready_uploads_ && diag::Perf()) {
        const auto counts = ready_uploads_->TakeCounters();
        if (counts.hits || counts.misses)
            LOGR("ready worker upload frame=%llu hits=%llu misses=%llu contended=%llu", (unsigned long long)frame_,
                 (unsigned long long)counts.hits, (unsigned long long)counts.misses, (unsigned long long)counts.contended);
    }
    if (ready_serial_uploads_ && diag::Perf()) {
        const auto counts = ready_serial_uploads_->TakeCounters();
        if (counts.hits || counts.misses)
            LOGR("ready serial upload frame=%llu hits=%llu misses=%llu contended=%llu", (unsigned long long)frame_,
                 (unsigned long long)counts.hits, (unsigned long long)counts.misses, (unsigned long long)counts.contended);
    }

    // DrawBatch has joined all recording workers before Present. Include their rings, not only lane zero's.
    if (diag::Perf()) {
        g_perf.measure_contained = bool(lanes_[0]->contained_uploads);
        g_perf.measure_lane_vertex = bool(lanes_[1]->lane_uploads);
        if (g_perf.measure_lane_vertex) {
            g_perf.lane_vertex_epoch = lane_vertex_epoch_;
            ++g_perf.lane_vertex_frames[use_lane_vertex_];
        }
        UploadGrowth growth;
        CurrentFrame().texels.growth.DrainInto(growth);
        for (size_t lane_index = 0; lane_index < lanes_.size(); ++lane_index) {
            auto& lane = lanes_[lane_index];
            lane->rings[frame_ % kFrames].growth.DrainInto(growth);
            g_perf.draws += lane->perf.successful_draws;
            CollectLanePerf(g_perf.lanes[lane_index], lane->perf);
            for (const UploadChunk& c : lane->rings[frame_ % kFrames].list) g_perf.upload_bytes += c.used;
            for (size_t i = 0; i < 3; ++i) CollectUploadSample(g_perf.uploads[i], lane->uploads[i]);
            for (size_t i = 0; i < 2; ++i) {
                g_perf.snapshots.calls[i] += std::exchange(lane->snapshots.calls[i], 0);
                g_perf.snapshots.hits[i] += std::exchange(lane->snapshots.hits[i], 0);
                g_perf.snapshots.bytes[i] += std::exchange(lane->snapshots.bytes[i], 0);
                for (size_t j = 0; j < 4; ++j)
                    g_perf.snapshots.misses[i][j] += std::exchange(lane->snapshots.misses[i][j], 0);
            }
        }
        uint64_t bytes = 0, chunks = 0;
        for (const auto& lane : lanes_)
            for (const auto& ring : lane->rings) CountUploadCapacity(ring, bytes, chunks);
        for (const auto& f : frames_) CountUploadCapacity(f.texels, bytes, chunks);
        g_perf.upload_capacity = bytes;
        g_perf.upload_chunks = chunks;
        g_perf.upload_capacity_peak = std::max(g_perf.upload_capacity_peak, bytes);
        g_perf.upload_chunks_peak = std::max(g_perf.upload_chunks_peak, chunks);
        if (growth.count) {
            LOGR("perf synchronous upload heap growth frame=%llu: %llu chunks, %.2f MiB, %.3f ms summed, %.3f ms longest",
                 static_cast<unsigned long long>(frame_), static_cast<unsigned long long>(growth.count),
                 growth.bytes / 1048576.0, growth.total_ns / 1e6, growth.longest_ns / 1e6);
        }
    }
    presents_++;
    virtual_texture_pages_ = kVirtualTexturePages;
    // All recording lanes have joined. Retire the old counters before changing eligibility.
    const bool current = compare36_ ? city36_ : small_city_;
    const bool next_city = small_city_bypass_ ? WaitForSingleObject(small_city_bypass_, 0) == WAIT_TIMEOUT : current;
    if (combined_renderer_ && (++city_frames_ == 300 || next_city != current)) {
        uint64_t mapped = 0, bytes = 0, outside = 0;
        for (auto& lane : lanes_) {
            mapped += std::exchange(lane->mapped_draws, 0);
            bytes += std::exchange(lane->mapped_bytes, 0);
            outside += std::exchange(lane->outside_draws, 0);
        }
        LOGR("D3D12: city %u frames mapped=%llu bound_bytes=%llu outside=%llu small=%u next=%u wide=%u",
             city_frames_, mapped, bytes, outside, unsigned(small_city_), unsigned(next_city), unsigned(city36_));
        city_frames_ = 0;
        if (compare36_) city36_ = next_city;
        else small_city_ = next_city;
    }
    if (shadow_views_ || shadow_bypass_) city_pool_.BeginShadowFrame();
    if (shadow_bypass_) {
        const bool next = WaitForSingleObject(shadow_bypass_, 0) == WAIT_TIMEOUT && !city_pool_.ShadowFailed();
        if (++shadow_frames_ == 300 || shadow_views_ != next) {
            gpu::MappedCaptures::ShadowStats stats;
            for (auto& lane : lanes_) {
                auto& w = lane->shadow;
                stats.hits += std::exchange(w.hits, 0);
                stats.direct += std::exchange(w.direct, 0);
                stats.requested += std::exchange(w.requested, 0);
                stats.audited += std::exchange(w.audited, 0);
                stats.written += std::exchange(w.written, 0);
            }
            LOGR("Static shadows mode=%u frames=%u hits=%llu direct=%llu requested=%llu audited=%llu written=%llu failed=%u next=%u",
                 unsigned(shadow_views_), shadow_frames_, stats.hits, stats.direct, stats.requested, stats.audited,
                 stats.written, unsigned(city_pool_.ShadowFailed()), unsigned(next));
            shadow_frames_ = 0;
            shadow_views_ = next;
        }
    }
    if (copy_request_) AdvanceBatchCopies();
    if (lifetime_ || lifetime_request_) {
        const bool begin = lifetime_request_ && WaitForSingleObject(lifetime_request_, 0) == WAIT_OBJECT_0;
        if (begin) {
            CloseHandle(lifetime_request_);
            lifetime_request_ = nullptr;
        }
        AdvanceLifetime(begin);
    }
    if (sparse_writes_) {
        const bool request = sparse_survey_request_ && WaitForSingleObject(sparse_survey_request_, 0) == WAIT_OBJECT_0;
        if (request) {
            CloseHandle(sparse_survey_request_);
            sparse_survey_request_ = nullptr;
        }
        AdvanceSparseWrites(request, WaitForSingleObject(sparse_write_stop_, 0) == WAIT_OBJECT_0);
        if (!sparse_writes_) {
            CloseHandle(sparse_write_stop_);
            sparse_write_stop_ = nullptr;
            if (sparse_survey_request_) CloseHandle(sparse_survey_request_);
            sparse_survey_request_ = nullptr;
        }
    }
    if (sparse_upload_probe_) {
        // All draw workers have joined before the owner presents.
        for (auto& lane : *sparse_upload_probe_) lane.frame_visits = 0;
        if (presents_ % 60 == 0) {
            auto take = [&](uint64_t SparseUploadLane::*field) {
                uint64_t value = 0;
                for (auto& lane : *sparse_upload_probe_) value += std::exchange(lane.*field, 0);
                return value;
            };
            const uint64_t chunks = take(&SparseUploadLane::unmarked_chunks);
            LOGR("sparse vertex uploads present=%llu frames=60 hit_ranges=%llu hit_bytes=%llu "
                 "miss_ranges=%llu miss_bytes=%llu outside_limits=%llu over_budget=%llu invalid=%llu "
                 "scanned=%llu scanned_bytes=%llu would_skip_chunks=%llu would_skip_bytes=%llu kept_runs=%llu",
                 (unsigned long long)presents_, take(&SparseUploadLane::hits), take(&SparseUploadLane::hit_bytes),
                 take(&SparseUploadLane::misses), take(&SparseUploadLane::miss_bytes), take(&SparseUploadLane::outside_limits),
                 take(&SparseUploadLane::over_budget), take(&SparseUploadLane::invalid), take(&SparseUploadLane::scanned),
                 take(&SparseUploadLane::scanned_bytes), chunks, chunks * 256, take(&SparseUploadLane::kept_runs));
        }
    }
    if (layered_compare_ && layered_device_ && presents_ % 240 == 0) {
        layered_frame_enabled_ = !layered_frame_enabled_;
        LOGR("Shared depth/normal comparison next_present=%llu enabled=%u",
             (unsigned long long)presents_, unsigned(layered_frame_enabled_));
    }
    frame_++;
    if (compare_shader_io_ && frame_ % 600 == 0) {
        compact_shader_io_ = !compact_shader_io_;
        LOGR("Shader I/O comparison frame=%llu compact=%u", (unsigned long long)frame_, unsigned(compact_shader_io_));
    }
    if (compare_contained_uploads_ && frame_ % 600 == 0) {
        use_contained_uploads_ = !use_contained_uploads_;
        LOGR("Contained vertex upload: enabled=%u frame=%llu compare=1", unsigned(use_contained_uploads_),
             (unsigned long long)frame_);
    }
    const auto post_stats = post_stamp();
    HashAhead();
    frame_textures_.clear();
    const auto post_hash = post_stamp();
    Frame& next = CurrentFrame();
    const bool measure_fence = diag::Perf();
    const auto fence_began = measure_fence ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    WaitFence(next.fence);
    if (lifetime_) {
        const auto done = fence_->GetCompletedValue();
        if (done == UINT64_MAX || done < next.fence) lifetime_->tracker.Invalidate();
    }
    if (measure_fence) diag::frame_fence.Add(uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - fence_began).count()));
    RetireGpuTiming();
    if (batch_timing_.Pending()) batch_timing_.Retire(fence_->GetCompletedValue());
    if (serial_timing_.Pending()) serial_timing_.Retire(fence_->GetCompletedValue());
    const auto post_fence = post_stamp();
    LandCpuReads();
    const auto post_reads = post_stamp();
    next.alloc->Reset();
    next.garbage.clear();
    RecycleUiSlots(next);
    const auto released_before = post_start ? hitch::elapsed[hitch::UploadRelease].load(std::memory_order_relaxed) : 0;
    RecycleLanes();
    Recycle(next.texels);
    const auto released = post_start ? hitch::elapsed[hitch::UploadRelease].load(std::memory_order_relaxed) - released_before : 0;
    hd_ui_ = app::kGame.hd_ui && app::kGame.hd_ui();
    if (texturedumper::Update()) ReleasePackTextures();
    L().cl->Reset(next.alloc.Get(), nullptr);
    Begin();
    BeginGpuTiming();

    batch_timing_.Begin(frame_);
    serial_timing_.Begin(frame_, !ext_ && !cap_);
    const auto post_recycle = post_stamp();
    fps_frames_++;
    auto now = std::chrono::steady_clock::now();
    double secs = std::chrono::duration<double>(now - fps_start_).count();
    if (secs >= 0.5) {
        if (variant_warmup_.PendingWrite()) {
            std::lock_guard lock(shared_lock_);
            variant_warmup_.Flush();
        }
        if (size_t used = used_warm_variants_.exchange(0, std::memory_order_relaxed))
            LOGR("D3D12: %zu draw variant lookups used startup-prepared guest shaders", used);
        fps_ = fps_frames_ / secs;
        fps_frames_ = 0;
        fps_start_ = now;
    }
    if (diag::Perf()) {
        LogPerf();
        if (compare_wide_tiles_ && !g_perf.frames && ++wide_tile_reports_ == 4) {
            wide_tile_reports_ = 0;
            wide_tiles_ = !wide_tiles_;
            LOGR("D3D12: ordered tiled batch epoch %llu enabled=%u next frame %llu",
                 (unsigned long long)++wide_tile_epoch_, unsigned(wide_tiles_), (unsigned long long)frame_);
        }
        if (compare_lane_vertex_ && !g_perf.frames && ++lane_vertex_reports_ == 4) {
            lane_vertex_reports_ = 0;
            ++lane_vertex_epoch_;
            use_lane_vertex_ = !use_lane_vertex_;
            LOGR("D3D12: worker-local vertex reuse epoch %llu enabled=%u next frame %llu",
                 (unsigned long long)lane_vertex_epoch_, unsigned(use_lane_vertex_), (unsigned long long)frame_);
        }
        if (parent_upload_probe_ && !g_perf.frames) {
            const auto p = parent_upload_probe_->Take();
            LOGR("parent upload probe window: sampled/recorded/skipped %llu/%llu/%llu draws, copied %llu draws %.3f MiB, skipped %.3f MiB; "
                 "prior joined cross-lane spans %.3f MiB, whole same-resource %llu draws %.3f MiB, split/partial %llu/%llu; "
                 "concurrent-only whole candidates %llu draws %.3f MiB (not additive savings); table evictions/invalidations/joins %llu/%llu/%llu; analysis %.3f ms",
                (unsigned long long)p.sampled, (unsigned long long)p.recorded, (unsigned long long)p.skipped,
                (unsigned long long)p.copied_draws, p.copied_bytes / 1048576.0, p.skipped_bytes / 1048576.0,
                p.prior_span_bytes / 1048576.0, (unsigned long long)p.prior_draws, p.prior_bytes / 1048576.0,
                (unsigned long long)p.split_draws, (unsigned long long)p.partial_draws,
                (unsigned long long)p.concurrent_draws, p.concurrent_bytes / 1048576.0,
                (unsigned long long)p.evictions, (unsigned long long)p.invalidations, (unsigned long long)p.joins,
                std::exchange(parent_probe_ms_, 0.0));
            LOGR("parent upload source union: %llu complete-draw copied ranges, %llu written bytes, %llu unique bytes, "
                 "%llu repeated within lanes, %llu repeated across lane unions (per sampled parent and joined batch)",
                (unsigned long long)p.copied_ranges, (unsigned long long)p.copied_bytes, (unsigned long long)p.union_bytes,
                (unsigned long long)(p.copied_bytes - p.lane_union_bytes),
                (unsigned long long)(p.lane_union_bytes - p.union_bytes));
            LOGR("parent upload lane containment: earlier aligned allocation %llu ranges %llu bytes; full fetch and index guards %llu ranges %llu bytes; "
                 "unmatched with truncated %zu-range history %llu ranges %llu bytes (sampled lane/batch only)",
                 (unsigned long long)p.enclosing_ranges, (unsigned long long)p.enclosing_bytes,
                 (unsigned long long)p.safe_ranges, (unsigned long long)p.safe_bytes, ParentUploadProbe::kLookback,
                 (unsigned long long)p.limited_ranges, (unsigned long long)p.limited_bytes);
        }
    }
    if (post_start) {
        const auto end = hitch::Now();
        if (end - post_start > 3'000'000 && hitch::context.load(std::memory_order_relaxed) == post_epoch) {
            LOGR("Hitch post frame=%llu driver=%u total_ms=%.3f latency_ms=%.3f stats_ms=%.3f hash_ms=%.3f "
                 "fence_ms=%.3f land_ms=%.3f recycle_ms=%.3f logger_ms=%.3f upload_release_ms=%.3f",
                 (unsigned long long)frame_, unsigned((post_epoch & 2) != 0), hitch::Ms(end - post_start),
                 hitch::Ms(post_latency - post_start), hitch::Ms(post_stats - post_latency),
                 hitch::Ms(post_hash - post_stats), hitch::Ms(post_fence - post_hash),
                 hitch::Ms(post_reads - post_fence), hitch::Ms(post_recycle - post_reads),
                 hitch::Ms(end - post_recycle), hitch::Ms(released));
        }
    }
    presentation_.BeginFrame();
    const uint32_t shadow_side = app::kGame.shadow_resolution ? app::kGame.shadow_resolution() : 0;
    if (float scale = app::D3D12RenderScale(guest_h_, {swap_w_, swap_h_}); scale != scale_ || shadow_side != shadow_side_) {
        Submit(true);
        if (scale != scale_) {
            DropTargets();
            LOGR("D3D12: render scale %.3f", scale);
        } else if (!ext_) {
            // Only explicitly rescaled depth targets need rebuilding. The two resolves
            // and their stacked view follow the producing target on their next writes.
            std::erase_if(targets_, [&](const auto& entry) {
                const auto& [key, target] = entry;
                if (!target.depth || !(key >> 63)) return false;
                free_dsv_.push_back(target.view);
                span_clears_.erase(&target);
                return true;
            });
            Unbind();
        }
        if (shadow_side != shadow_side_) LOGR("D3D12: shadow map side %u (0=automatic)", shadow_side);
        shadow_side_ = shadow_side;
        scale_ = scale;
        if (ext_) ext_->Reset(*this);
    }
    if (app::Get().msaa != msaa_set_) {
        Submit(true);
        DropTargets();
        msaa_set_ = app::Get().msaa;
        msaa_ = Samples(msaa_set_);
        if (ext_) ext_->Reset(*this);
    }
    if (ext_ && ext_->Settings()) {
        Submit(true);
        DropTargets();
        ext_->Reset(*this);
    }
}

// Extension passes

// the draw state set since is set again by the next draw
void D3D12Backend::Unbind() {
    Lane& lane = L();
    std::fill(std::begin(lane.const_gpu), std::end(lane.const_gpu), 0);
    lane.binds = {};
    lane.tables[0].clear();
    lane.tables[1].clear();
    if (OnRenderThread()) unbinds_++;
}

// a copy of the target to read while drawing to it; a multisampled one is resolved into it
ID3D12Resource* D3D12Backend::Feedback(Target& t) {
    if (t.depth) return nullptr;
    bool ms = t.samples > 1;
    if (!t.fb) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC d = t.res->GetDesc();
        d.Flags = D3D12_RESOURCE_FLAG_NONE;
        d.SampleDesc.Count = 1;
        if (ms) d.Format = t.fmt;
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, t.fb_state, nullptr,
                                                 IID_PPV_ARGS(&t.fb)))) {
            return nullptr;
        }
    }
    auto read = ms ? D3D12_RESOURCE_STATE_RESOLVE_SOURCE : D3D12_RESOURCE_STATE_COPY_SOURCE;
    auto write = ms ? D3D12_RESOURCE_STATE_RESOLVE_DEST : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(t.res.Get(), t.state, read);
    Transition(t.fb.Get(), t.fb_state, write);
    if (ms)
        L().cl->ResolveSubresource(t.fb.Get(), 0, t.res.Get(), 0, t.fmt);
    else
        L().cl->CopyResource(t.fb.Get(), t.res.Get());
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    return t.fb.Get();
}

// a full screen pipeline of hlsl's vs and entry, kept by its source; null when it cannot be made
ID3D12PipelineState* D3D12Backend::EnsurePassPipeline(const std::string& hlsl, const char* entry, DXGI_FORMAT rtv,
                                                      float blend) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t key = Hash64(entry, std::strlen(entry), Hash64(hlsl.data(), hlsl.size(), seed));
    auto& pso = pass_pipelines_[key];
    if (pso) return pso.Get();
    std::vector<uint8_t> vs;
    std::vector<uint8_t> ps;
    if (!CompileHlsl("#define vs main\n" + hlsl, L"vs_6_0", vs)) return nullptr;
    if (!CompileHlsl(std::string("#define ") + entry + " main\n" + hlsl, L"ps_6_0", ps)) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs.data(), vs.size()};
    d.PS = {ps.data(), ps.size()};
    D3D12_RENDER_TARGET_BLEND_DESC& b = d.BlendState.RenderTarget[0];
    b.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    if (blend >= 0) {
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = 1;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

void D3D12Backend::ShaderView(ID3D12Resource* res, DXGI_FORMAT fmt, uint32_t slot) {
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = res ? fmt : DXGI_FORMAT_R8G8B8A8_UNORM;
    v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    v.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(res, &v, ViewCpu(slot));
}

// one triangle over the viewport: p in b1, the views table from t0, s0 linear and s1 point, both clamped
// s0 linear, s1 point, both clamped
D3D12_GPU_DESCRIPTOR_HANDLE D3D12Backend::LinearSamplers() {
    D3D12_SAMPLER_DESC linear{};
    linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    linear.MaxLOD = D3D12_FLOAT32_MAX;
    D3D12_SAMPLER_DESC point = linear;
    point.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    D3D12_SAMPLER_DESC pair[2] = {linear, point};
    return SamplerTable(SamplerRun(pair, 2));
}

void D3D12Backend::FullScreen(ID3D12PipelineState* pso, uint32_t views, const float p[8]) {
    D3D12_GPU_DESCRIPTOR_HANDLE samplers = LinearSamplers();
    L().cl->SetPipelineState(pso);
    L().cl->SetGraphicsRootConstantBufferView(kRootFlow, UploadConstants(p, 8 * sizeof(float)));
    L().cl->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    L().cl->SetGraphicsRootDescriptorTable(kRootPsSamplers, samplers);
    L().cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    L().cl->DrawInstanced(3, 1, 0, 0);
    Unbind();
}

void D3D12Backend::Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha,
                        uint32_t taps, float mul, DXGI_FORMAT rtv) {
    ID3D12PipelineState* pso = EnsurePassPipeline(kBlitHlsl, "blit", rtv, -1);
    if (!pso) return;
    uint32_t views = AllocViews(kPsTextures);
    ShaderView(src, fmt, views);
    NullViews(views + 1, kPsTextures - 1);
    float p[8] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3], gamma ? 1.0f : 0.0f, alpha ? 1.0f : 0.0f, float(taps),
                  mul};
    FullScreen(pso, views, p);
}

void D3D12Backend::Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                        uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                        const float p[8], float blend) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, entry, rtv, blend);
    if (!pso) return;
    uint32_t views = AllocViews(kPsTextures);
    for (uint32_t i = 0; i < 3; i++) ShaderView(src[i], fmt[i], views + i);
    NullViews(views + 3, kPsTextures - 3);
    L().cl->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    L().cl->RSSetViewports(1, &vp);
    L().cl->RSSetScissorRects(1, &sc);
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        L().cl->OMSetBlendFactor(f);
    }
    FullScreen(pso, views, p);
}

// Capture

void D3D12Backend::StartCapture() {
    serial_timing_.Discard();
    // without XEX_CAPTURE_DIR, beside the exe
    std::filesystem::path root = diag::CaptureDir();
    if (root.empty()) root = app::ExeDir() / "captures";
    cap_dir_ = root / ("frame_" + std::to_string(presents_));
    std::error_code ec;
    std::filesystem::create_directories(cap_dir_, ec);
    cap_ = _wfopen((cap_dir_ / "draws.txt").c_str(), L"w");
    cap_i_ = 0;
    cap_rt_ = nullptr;
    cap_shaders_.clear();
    auto hex_filter = [](const char* name, uint64_t maximum) -> uint64_t {
        char value[32];
        const DWORD n = GetEnvironmentVariableA(name, value, sizeof(value));
        if (!n || n >= sizeof(value)) return 0;
        const char* first = value;
        if (n > 2 && value[0] == '0' && (value[1] == 'x' || value[1] == 'X')) first += 2;
        uint64_t parsed = 0;
        const auto result = std::from_chars(first, value + n, parsed, 16);
        return result.ec == std::errc{} && result.ptr == value + n && parsed <= maximum ? parsed : 0;
    };
    cap_shader_key_ = hex_filter("XEX_CAPTURE_PS", UINT64_MAX);
    cap_resolve_base_ = uint32_t(hex_filter("XEX_CAPTURE_RESOLVE", UINT32_MAX));
    cap_shader_draws_ = cap_resolve_images_ = 0;
    StartPixelCapture();
    StartSampleCapture();
    if (cap_ && (cap_shader_key_ || cap_resolve_base_))
        std::fprintf(cap_, "extra capture ps %016llx resolve %08X limits 16 draw pairs / 8 destinations\n",
                     static_cast<unsigned long long>(cap_shader_key_), cap_resolve_base_);
    if (cap_) LOGR("capture: frame %llu into %ls", static_cast<unsigned long long>(presents_), cap_dir_.c_str());
}

// the frame ends: its last target and the picture presented saved
void D3D12Backend::FinishCapture(const xenos::TextureFetch& front) {
    serial_timing_.Discard();
    FinishSampleCapture();
    CapStep(nullptr);
    SavePresentedFrame(front);
    FinishPixelCapture();
    std::fclose(cap_);
    cap_ = nullptr;
    LOGR("capture: %u steps saved", cap_i_);
}

void D3D12Backend::SavePresentedFrame(const xenos::TextureFetch& front) {
    auto resolved = resolved_.find(ResolvedKey(front.base, 0));
    if (resolved != resolved_.end()) {
        Resolved& r = resolved->second;
        uint32_t w = uint32_t(std::ceil(r.width * r.scale));
        uint32_t h = uint32_t(std::ceil(r.height * r.scale));
        // The front fetch may swizzle channels; match ShowFrame rather than the raw resource channel order.
        const UINT mapping = ComponentMapping(front);
        if (cap_) std::fprintf(cap_, "present base %08X swizzle %u %u %u %u view %u mapping %08X\n", front.base,
                     unsigned(front.swizzle[0]), unsigned(front.swizzle[1]), unsigned(front.swizzle[2]),
                     unsigned(front.swizzle[3]), unsigned(r.format), mapping);
        CapSave(r.res.Get(), r.state, r.format, 1, false, w, h, 1, "present", mapping, true);
    }
}

void D3D12Backend::StartSampleCapture() {
    cap_samples_ = false;
    cap_sample_steps_.clear();
    const char* enabled = std::getenv("XEX_CAPTURE_SAMPLES");
    if (!cap_ || !enabled || std::strcmp(enabled, "1") != 0) return;
    try {
        cap_sample_steps_.reserve(kCaptureSamples);
    } catch (const std::bad_alloc&) {
        std::fprintf(cap_, "sample capture failed: no step storage\n");
        return;
    }
    if (!cap_sample_heap_) {
        D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kCaptureSamples, 0};
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const auto buffer = BufferDesc(uint64_t(kCaptureSamples) * sizeof(uint64_t));
        HRESULT hr = dev_->CreateQueryHeap(&desc, IID_PPV_ARGS(&cap_sample_heap_));
        if (SUCCEEDED(hr))
            hr = dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&cap_sample_read_));
        if (FAILED(hr)) {
            cap_sample_heap_.Reset();
            cap_sample_read_.Reset();
            std::fprintf(cap_, "sample capture failed: allocation %08X\n", uint32_t(hr));
            return;
        }
    }
    cap_samples_ = true;
}

void D3D12Backend::FinishSampleCapture() {
    if (!std::exchange(cap_samples_, false)) return;
    const UINT n = UINT(cap_sample_steps_.size());
    // Only completed queries in this capture have slots. Other steps are unknown, never zero.
    if (!n || open_queries_ || extended_queries_.Open()) {
        std::fprintf(cap_, "sample capture unavailable: no draws or title query open\n");
        return;
    }
    L().cl->ResolveQueryData(cap_sample_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, 0, n, cap_sample_read_.Get(), 0);
    Submit(true);
    const D3D12_RANGE range{0, size_t(n) * sizeof(uint64_t)};
    const HRESULT removed = dev_->GetDeviceRemovedReason();
    const auto done = fence_->GetCompletedValue();
    uint64_t* samples = nullptr;
    const HRESULT hr = FAILED(removed) ? removed : done == UINT64_MAX || done < fence_value_ ? E_PENDING :
        cap_sample_read_->Map(0, &range, reinterpret_cast<void**>(&samples));
    if (FAILED(hr)) {
        std::fprintf(cap_, "sample capture failed: readback %08X\n", uint32_t(hr));
        return;
    }
    for (UINT i = 0; i < n; ++i)
        std::fprintf(cap_, "sample count %u %llu\n", cap_sample_steps_[i], static_cast<unsigned long long>(samples[i]));
    const D3D12_RANGE none{0, 0};
    cap_sample_read_->Unmap(0, &none);
    std::fprintf(cap_, "sample capture recorded %u limit %u\n", n, kCaptureSamples);
}

void D3D12Backend::StartPixelCapture() {
    cap_pixel_enabled_ = false;
    cap_pixel_error_ = S_OK;
    cap_pixels_.clear();
    std::fill(std::begin(cap_pixel_skips_), std::end(cap_pixel_skips_), 0);
    if (!cap_) return;
    char value[64];
    const DWORD n = GetEnvironmentVariableA("XEX_CAPTURE_PIXEL", value, sizeof(value));
    if (!n) return;
    bool valid = n < sizeof(value);
    if (valid) {
        const auto x = std::from_chars(value, value + n, cap_pixel_x_);
        valid = x.ec == std::errc{} && x.ptr != value + n && *x.ptr == ',';
        if (valid) {
            const auto y = std::from_chars(x.ptr + 1, value + n, cap_pixel_y_);
            valid = y.ec == std::errc{} && y.ptr == value + n;
        }
    }
    if (!valid) {
        std::fprintf(cap_, "pixel history disabled: XEX_CAPTURE_PIXEL must be unsigned decimal x,y\n");
        return;
    }
    cap_pixel_enabled_ = true;
    cap_pixels_.reserve(kCapturePixels);
    std::fprintf(cap_, "pixel history target-local guest %u,%u; host=floor((guest+0.5)*target_scale); "
                 "raw RT0 RGBA8, no gamma/swizzle; limit %u; replay tiles sample different global positions\n",
                 cap_pixel_x_, cap_pixel_y_, kCapturePixels);
    std::fprintf(cap_, "pixel history samples follow draws only; consult draws.txt for intervening clears, "
                 "resolves and target changes\n");
}

void D3D12Backend::CapPixel(const Bound& bound, uint32_t step) {
    if (!cap_pixel_enabled_) return;
    auto skip = [&](uint32_t reason, const char* text) {
        ++cap_pixel_skips_[reason];
        std::fprintf(cap_, "     pixel skip %s\n", text);
    };
    Target* t = bound.rt0;
    if (!t || !t->res) return skip(0, "no-used-RT0");
    if (t->samples != 1) return skip(2, "MSAA");
    const D3D12_RESOURCE_DESC desc = t->res->GetDesc();
    if (t->depth || t->fmt != DXGI_FORMAT_R8G8B8A8_UNORM || desc.SampleDesc.Count != 1 ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
        (desc.Format != DXGI_FORMAT_R8G8B8A8_TYPELESS && desc.Format != DXGI_FORMAT_R8G8B8A8_UNORM))
        return skip(1, "unsupported-format");
    if (cap_pixel_x_ >= bound.w || cap_pixel_y_ >= bound.h || !std::isfinite(t->scale) || t->scale <= 0)
        return skip(3, "out-of-bounds");
    const double hx = std::floor((double(cap_pixel_x_) + 0.5) * t->scale);
    const double hy = std::floor((double(cap_pixel_y_) + 0.5) * t->scale);
    if (hx >= desc.Width || hy >= desc.Height) return skip(3, "out-of-bounds");
    if (cap_pixels_.size() == kCapturePixels) return skip(4, "record-limit");
    if (FAILED(cap_pixel_error_)) return skip(5, "readback-allocation-failed");
    if (!cap_pixel_read_) {
        const D3D12_HEAP_PROPERTIES heap{D3D12_HEAP_TYPE_READBACK};
        const D3D12_RESOURCE_DESC buffer = BufferDesc(uint64_t(kCapturePixels) * kCapturePixelStride);
        cap_pixel_error_ = dev_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&cap_pixel_read_));
        if (FAILED(cap_pixel_error_)) {
            std::fprintf(cap_, "pixel history allocation failed %08X\n", uint32_t(cap_pixel_error_));
            return skip(5, "readback-allocation-failed");
        }
    }
    const uint64_t offset = uint64_t(cap_pixels_.size()) * kCapturePixelStride;
    const uint32_t x = uint32_t(hx), y = uint32_t(hy);
    cap_pixels_.push_back({step, x, y});
    const D3D12_RESOURCE_STATES prior = t->state;
    Transition(t->res.Get(), t->state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{cap_pixel_read_.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = {offset, {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT}};
    const D3D12_TEXTURE_COPY_LOCATION src{t->res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    const D3D12_BOX box{x, y, 0, x + 1, y + 1, 1};
    L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    Transition(t->res.Get(), t->state, prior);
    std::fprintf(cap_, "     pixel record %zu host %u %u\n", cap_pixels_.size() - 1, x, y);
}

void D3D12Backend::FinishPixelCapture() {
    if (!cap_pixel_enabled_) return;
    bool complete = SUCCEEDED(cap_pixel_error_);
    if (!cap_pixels_.empty()) {
        Submit(true);
        const HRESULT removed = dev_->GetDeviceRemovedReason();
        const SIZE_T end = (cap_pixels_.size() - 1) * kCapturePixelStride + 4;
        const D3D12_RANGE range{0, end};
        uint8_t* pixels = nullptr;
        HRESULT hr = FAILED(removed) ? removed : fence_->GetCompletedValue() < fence_value_ ? E_PENDING :
            cap_pixel_read_->Map(0, &range, reinterpret_cast<void**>(&pixels));
        if (FAILED(hr)) {
            std::fprintf(cap_, "pixel history readback failed %08X; no valid samples\n", uint32_t(hr));
            complete = false;
        } else {
            FILE* out = _wfopen((cap_dir_ / "pixel_history.csv").c_str(), L"w");
            if (!out) {
                std::fprintf(cap_, "pixel history file open failed\n");
                complete = false;
            } else {
                std::fprintf(out, "step,host_x,host_y,r,g,b,a\n");
                for (size_t i = 0; i < cap_pixels_.size(); ++i) {
                    const CapturedPixel& s = cap_pixels_[i];
                    const uint8_t* p = pixels + i * kCapturePixelStride;
                    std::fprintf(out, "%u,%u,%u,%u,%u,%u,%u\n", s.step, s.x, s.y,
                                 unsigned(p[0]), unsigned(p[1]), unsigned(p[2]), unsigned(p[3]));
                }
                const bool failed = std::ferror(out) != 0;
                if (std::fclose(out) != 0 || failed) {
                    std::fprintf(cap_, "pixel history write failed; CSV incomplete\n");
                    complete = false;
                }
            }
            const D3D12_RANGE none{0, 0};
            cap_pixel_read_->Unmap(0, &none);
        }
        // Keep ownership through the submitted copies, including diagnostic readback/file failures.
        Release(std::move(cap_pixel_read_));
    }
    std::fprintf(cap_, "pixel history %s: %zu recorded; skipped no-RT0 %u format %u MSAA %u bounds %u limit %u "
                 "readback %u; unchanged values do not prove the draw missed the pixel\n",
                 complete ? "saved" : "failed", cap_pixels_.size(), cap_pixel_skips_[0], cap_pixel_skips_[1],
                 cap_pixel_skips_[2], cap_pixel_skips_[3], cap_pixel_skips_[4], cap_pixel_skips_[5]);
    cap_pixel_enabled_ = false;
}

// the frame moves to another colour target: save the one it leaves
bool D3D12Backend::CapStep(Target* rt) {
    if (rt == cap_rt_) return false;
    Target* last = std::exchange(cap_rt_, rt);
    if (last) {
        char name[48];
        std::snprintf(name, sizeof(name), "%04u_%u_%ux%u", cap_i_, last->surface.base, last->width, last->height);
        CapSave(*last, name, last->range);
    }
    return last != nullptr;
}

// a float resolve's host texels as they are, which an 8 bit picture clips; rows packed, size in the name
void D3D12Backend::CapRaw(Resolved& r, const std::string& name) {
    static constexpr DXGI_FORMAT kFloats[] = {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                                              DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT};
    if (std::find(std::begin(kFloats), std::end(kFloats), r.format) == std::end(kFloats)) return;
    D3D12_RESOURCE_DESC d = r.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows = 0;
    UINT64 row_bytes = 0;
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_bytes, &total);
    ComPtr<ID3D12Resource> readback;
    D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(total);
    if (FAILED(dev_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback))))
        return;
    Transition(r.res.Get(), r.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{r.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Submit(true);
    uint8_t* p = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
    std::string file = name + "_" + std::to_string(d.Width) + "x" + std::to_string(rows) + "_" +
                       std::to_string(uint32_t(r.format)) + ".raw";
    std::ofstream out(cap_dir_ / file, std::ios::binary);
    for (UINT y = 0; y < rows; y++) out.write(reinterpret_cast<const char*>(p + y * fp.Footprint.RowPitch), row_bytes);
    readback->Unmap(0, nullptr);
}

void D3D12Backend::CapSave(Target& t, const std::string& name, float mul) {
    DXGI_FORMAT view = t.depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : ReadFormat(t);
    CapSave(t.res.Get(), t.state, view, t.samples, t.depth, t.w, t.h, t.depth ? 1 : mul, name);
}

void D3D12Backend::Capture(Target& t, const char* tag, float mul) {
    if (!cap_) return;
    char name[48];
    std::snprintf(name, sizeof(name), "%04u_%s_%u", cap_i_++, tag, t.surface.base);
    CapSave(t, name, mul);
}

// the registers that pick a step's targets and how it blends and tests
void D3D12Backend::CapState(const State& s) {
    std::fprintf(cap_, "     colour %08X %08X %08X %08X mask %08X surface %08X depth %08X %08X blend %08X stencil %08X\n",
                 ColorInfo(s, 0), ColorInfo(s, 1), ColorInfo(s, 2), ColorInfo(s, 3), s.Reg(kRbColorMask),
                 s.Reg(kRbSurfaceInfo), s.Reg(kRbDepthInfo), s.Reg(kRbDepthControl), s.Reg(kRbBlendControl0),
                 s.Reg(kRbStencilRefMask));
    uint32_t tl = s.Reg(kPaScWindowScissorTl);
    uint32_t br = s.Reg(kPaScWindowScissorBr);
    uint32_t wo = s.Reg(kPaScWindowOffset);
    std::fprintf(cap_, "     scissor %u %u %u %u%s offset %d %d viewport %g %g %g %g vte %08X tiled %u\n",
                 Bits(tl, 0, 15), Bits(tl, 16, 15), Bits(br, 0, 15), Bits(br, 16, 15),
                 Bits(tl, 31, 1) ? " no offset" : "", SignedBits(wo, 0, 15), SignedBits(wo, 16, 15),
                 s.RegF(kPaClVportXScale), s.RegF(kPaClVportXScale + 1), s.RegF(kPaClVportXScale + 2),
                 s.RegF(kPaClVportXScale + 3), s.Reg(kPaClVteCntl), s.tiled_height);
    std::fprintf(cap_, "     colour control %08X alpha ref %g mode %08X clip %08X\n", s.Reg(kRbColorControl),
                 s.RegF(kRbAlphaRef), s.Reg(kPaSuScModeCntl), s.Reg(kPaClClipCntl));
    std::fprintf(cap_, "     tile predicate %d %d %d %d\n", s.predicated.x1, s.predicated.y1,
                 s.predicated.x2, s.predicated.y2);
}

// a fetch constant as the guest wrote it, and the first bytes of a small texture as the host decodes them
void D3D12Backend::CapFetch(const uint32_t fetch[6], const xenos::TextureFetch& t) {
    std::fprintf(cap_, "       fetch %08X %08X %08X %08X %08X %08X\n", fetch[0], fetch[1], fetch[2], fetch[3], fetch[4],
                 fetch[5]);
    if (t.stacked_layers > 1)
        std::fprintf(cap_, "       stacked layers %u stride %08X\n", t.stacked_layers, xenos::Levels(t)[0].face_stride);
    constexpr uint32_t kSmallTexels = 256;
    constexpr size_t kShownBytes = 16;
    if (!t.base || t.width * t.height > kSmallTexels) return;
    std::vector<uint8_t> rows;
    uint32_t pitch = 0;
    xenos::LoadLevel(Guest(0), t, xenos::Levels(t)[0], 0, rows, pitch);
    std::fprintf(cap_, "       texels");
    for (size_t i = 0; i < std::min(rows.size(), kShownBytes); i++) std::fprintf(cap_, " %02X", rows[i]);
    std::fputc('\n', cap_);
}

// the float constants a shader reads, as the draw has them
void D3D12Backend::CapConstants(const char* stage, const uint8_t* be, const ShaderInfo& info) {
    bool relative = info.constants[0] == ~0ull && info.constants[1] == ~0ull;
    if (relative) std::fprintf(cap_, "     %s constants read relative\n", stage);
    for (uint32_t i = 0; i < 256; i++) {
        if (!relative && !(info.constants[i / 128] >> (i / 2 % 64) & 1)) continue;
        float v[4];
        for (uint32_t k = 0; k < 4; k++) {
            uint32_t bits = Be32(be + i * 16 + k * 4);
            std::memcpy(&v[k], &bits, 4);
        }
        std::fprintf(cap_, "     %s c%u %g %g %g %g\n", stage, i, v[0], v[1], v[2], v[3]);
    }
}

// each vertex fetch as the draw reads it, with the raw bytes of its element in the draw's first vertex
void D3D12Backend::CapStreams(const DrawArgs& a, const ShaderInfo& vs, uint32_t min, uint32_t max) {
    constexpr uint32_t kShownBytes = 16;
    std::fprintf(cap_, "     vertices %u to %u base %d\n", min, max, a.base_vertex);
    for (size_t k = 0; k < vs.fetches.size(); k++) {
        const StreamFetch& sf = a.streams[k];
        const VertexFetchConstant& f = sf.fetch;
        std::fprintf(cap_, "     vfetch %zu offset %u stride %u format %X swizzle %03X endian %u size %u", k, f.address,
                     f.stride, f.format, f.swizzle, sf.endian, sf.size);
        int64_t at = (int64_t(min) + a.base_vertex) * f.stride + f.address;
        if (sf.data && at >= sf.first && at + kShownBytes <= sf.size) {
            const uint8_t* p = sf.data + (at - sf.first);
            std::fprintf(cap_, " bytes");
            for (uint32_t i = 0; i < kShownBytes; i++) std::fprintf(cap_, " %02X", p[i]);
        }
        std::fputc('\n', cap_);
    }
}

// a shader's HLSL as the draw used it, once per capture in the shaders folder, named by its key in draws.txt
void D3D12Backend::CapShader(const Shader* sh, const ShaderOptions& opt, uint64_t key) {
    if (!cap_shaders_.insert(key).second) return;
    ShaderInfo info;
    std::string hlsl = TranslateShader(sh->stage, sh->code.data(), sh->code.size(), opt, info);
    for (const auto& [_, v] : packed_variants_) if (v.key == key) { SpecializePackedFetch(hlsl); break; }
    if (hd_ui_ && sh->stage == ShaderStage::Pixel) {
        std::lock_guard lock(shared_lock_);
        for (const auto& [original, v] : ui_variants_) {
            if (!v->building.load(std::memory_order_acquire) && v->key == key) {
                app::kGame.ui_shader(original, hlsl);
                break;
            }
        }
    }
    std::filesystem::path dir = cap_dir_ / "shaders";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char name[32];
    std::snprintf(name, sizeof(name), "%016llx.hlsl", static_cast<unsigned long long>(key));
    std::ofstream(dir / name, std::ios::binary) << hlsl;
}

// drawn into an 8 bit copy, read back and written as a BMP; waits for the GPU
void D3D12Backend::CapSave(ID3D12Resource* res, D3D12_RESOURCE_STATES& state, DXGI_FORMAT view, uint32_t samples,
                           bool depth, uint32_t w, uint32_t h, float mul, const std::string& name, UINT mapping,
                           bool display_gamma) {
    constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
    ID3D12PipelineState* pso = EnsureResolvePipeline(kBgra, samples > 1, false, display_gamma);
    if (!pso || !w || !h || free_rtv_.empty()) return;
    ComPtr<ID3D12Resource> copy;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC d = TextureDesc(kBgra, w, h);
    d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_STATES copy_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, copy_state, nullptr, IID_PPV_ARGS(&copy))))
        return;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT64 total = 0;
    dev_->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
    ComPtr<ID3D12Resource> readback;
    D3D12_HEAP_PROPERTIES rp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(total);
    if (FAILED(dev_->CreateCommittedResource(&rp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback))))
        return;
    uint32_t rtv = free_rtv_.back();
    dev_->CreateRenderTargetView(copy.Get(), nullptr, Rtv(rtv));
    uint32_t views = AllocViews(kPsTextures);
    NullViews(views + 1, kPsTextures - 1);
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Format = view;
    v.ViewDimension = samples > 1 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
    v.Shader4ComponentMapping = mapping;
    v.Texture2D.MipLevels = 1;
    Transition(res, state, D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE);
    dev_->CreateShaderResourceView(res, &v, ViewCpu(views));
    float cb[8] = {0, 0, float(w), float(h), float(samples), depth ? 1.0f : 0.0f, mul, 0};
    struct DisplayConstants { float pass[8]; GammaConstants gamma; } display;
    std::memcpy(display.pass, cb, sizeof(cb));
    display.gamma = gamma_;
    D3D12_GPU_VIRTUAL_ADDRESS addr = display_gamma ? UploadConstants(&display, sizeof(display)) :
                                                    UploadConstants(cb, sizeof(cb));
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Rtv(rtv);
    L().cl->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    L().cl->RSSetViewports(1, &vp);
    L().cl->RSSetScissorRects(1, &sc);
    L().cl->SetPipelineState(pso);
    L().cl->SetGraphicsRootConstantBufferView(kRootVsConsts, addr);
    L().cl->SetGraphicsRootConstantBufferView(kRootPsConsts, addr);
    L().cl->SetGraphicsRootDescriptorTable(kRootPsViews, ViewGuest(views));
    L().cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    L().cl->DrawInstanced(4, 1, 0, 0);
    Transition(copy.Get(), copy_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION dst{readback.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {}};
    dst.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION src{copy.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
    L().cl->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    Submit(true);
    uint8_t* p = nullptr;
    if (FAILED(readback->Map(0, nullptr, reinterpret_cast<void**>(&p)))) return;
    std::vector<uint8_t> px(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; y++) std::memcpy(&px[size_t(y) * w * 4], p + size_t(y) * fp.Footprint.RowPitch, w * 4);
    readback->Unmap(0, nullptr);
    WriteBmp(cap_dir_ / (name + ".bmp"), w, h, px);
}

// Queries

void D3D12Backend::BeginQuery(uint32_t q) {
    RejectExtended(QueryStatus::Unsupported, "mixed scalar and extended queries");
    q %= kQueryCount;
    if (!queries_[q].open) open_queries_++;
    queries_[q] = {0, true};
    L().cl->BeginQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
}

void D3D12Backend::EndQuery(uint32_t q) {
    q %= kQueryCount;
    if (!queries_[q].open) return;
    queries_[q].open = false;
    open_queries_--;
    L().cl->EndQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q);
    L().cl->ResolveQueryData(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, q, 1, query_read_.Get(), q * 8ull);
    // resolved in the next submission
    queries_[q].fence = fence_value_ + 1;
}

bool D3D12Backend::QueryResult(uint32_t q, uint32_t& samples) {
    q %= kQueryCount;
    const Query& query = queries_[q];
    if (query.open || !query.fence) return false;
    // the title waits on a result of the frame still being recorded: hand that much to the GPU
    if (query.fence > fence_value_) Submit(true);
    if (fence_->GetCompletedValue() < query.fence) return false;
    D3D12_RANGE range{q * 8ull, q * 8ull + 8};
    uint64_t* p = nullptr;
    if (FAILED(query_read_->Map(0, &range, reinterpret_cast<void**>(&p)))) return false;
    samples = uint32_t(std::min<uint64_t>(p[q], UINT32_MAX));
    D3D12_RANGE none{0, 0};
    query_read_->Unmap(0, &none);
    return true;
}

void D3D12Backend::RejectExtended(QueryStatus status, const char* reason) {
    if (extended_queries_.RejectActive(status)) {
        LOGW("D3D12: extended occlusion %s: %s", status == QueryStatus::Unsupported ? "unsupported" : "failed", reason);
    }
}

void D3D12Backend::BeginQueryExtended(uint32_t q) {
    extended_queries_.Begin(q);
    if (Lost() || extended_query_failed_) {
        RejectExtended(QueryStatus::Failed, "query resources unavailable");
        return;
    }
    if (open_queries_) {
        RejectExtended(QueryStatus::Unsupported, "mixed scalar and extended queries");
        return;
    }
    if (extended_query_heap_) return;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueryCount, 0};
    D3D12_HEAP_PROPERTIES readback{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC rd = BufferDesc(kQueryCount * sizeof(uint64_t));
    if (FAILED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&extended_query_heap_))) ||
        FAILED(dev_->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST,
                                            nullptr, IID_PPV_ARGS(&extended_query_read_)))) {
        extended_query_heap_.Reset();
        extended_query_read_.Reset();
        extended_query_failed_ = true;
        RejectExtended(QueryStatus::Failed, "query allocation failed");
    }
}

void D3D12Backend::EndQueryExtended(uint32_t q) { extended_queries_.End(q); }

void D3D12Backend::RetireExtended() {
    if (!extended_query_read_ || extended_queries_.Available() == extended_queries_.Capacity()) return;
    uint64_t completed = fence_->GetCompletedValue();
    if (Lost() || completed == UINT64_MAX) {
        extended_query_failed_ = true;
        extended_queries_.FailPending();
        return;
    }
    // Record reserves only future fences. Hundreds of light probes may poll the same completed value.
    if (completed <= retired_query_fence_) return;
    retired_query_fence_ = completed;
    bool ready = false;
    for (uint32_t i = 0; i < extended_queries_.Capacity(); i++) {
        uint64_t value = extended_queries_.Fence(i);
        if (value && value <= completed) {
            ready = true;
            break;
        }
    }
    if (!ready) return;
    D3D12_RANGE range{0, kQueryCount * sizeof(uint64_t)};
    uint64_t* values = nullptr;
    if (FAILED(extended_query_read_->Map(0, &range, reinterpret_cast<void**>(&values)))) {
        extended_query_failed_ = true;
        extended_queries_.FailPending();
        LOGE("D3D12: extended occlusion readback failed");
        return;
    }
    for (uint32_t i = 0; i < extended_queries_.Capacity(); i++) {
        uint64_t value = extended_queries_.Fence(i);
        if (value && value <= completed) {
            if (values[i * 2 + 1] > values[i * 2]) LOGE("D3D12: occlusion pass count exceeds total");
            extended_queries_.Retire(i, completed, values[i * 2], values[i * 2 + 1]);
        }
    }
    D3D12_RANGE none{0, 0};
    extended_query_read_->Unmap(0, &none);
}

QueryStatus D3D12Backend::QueryResultExtended(uint32_t q, QueryCounts& counts) {
    if (Lost() || extended_query_failed_) return QueryStatus::Failed;
    QueryStatus status = extended_queries_.Result(q, counts);
    if (status != QueryStatus::Pending) return status;
    // Every physical pair begins and ends within one draw. Logical queries may span any number of submissions.
    if (extended_queries_.LastFence(q) > fence_value_ && !open_queries_) Submit(true);
    RetireExtended();
    return extended_queries_.Result(q, counts);
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<D3D12Backend>(); }

bool PrepareD3D12PassShaders() {
    auto compile = [](const std::string& src, const char* entry) {
        std::vector<uint8_t> code;
        return CompileHlsl("#define vs main\n" + src, L"vs_6_0", code) &&
               CompileHlsl(std::string("#define ") + entry + " main\n" + src, L"ps_6_0", code);
    };
    // CapSave also resolves unfiltered targets through the display gamma ramp.
    for (bool ms : {false, true})
        for (bool gamma : {false, true})
            if (!compile(ResolveSource(ms, false, gamma, false), "ps")) return false;
    return compile(ResolveSource(false, true, true, false), "ps") &&
           compile(ResolveSource(false, true, false, false), "ps") && compile(kBlitHlsl, "blit");
}

bool PrepareD3D12Pipelines(std::span<const PipelineInput> inputs) {
    return std::make_unique<D3D12Backend>()->PreparePipelines(inputs);
}

}  // namespace gpu
