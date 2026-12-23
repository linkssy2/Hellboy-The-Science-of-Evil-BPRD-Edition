#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>

#include "app/app.h"
#include "gpu/shader_object.h"
#include "gpu/gamma_ramp.h"
#include "gpu/state.h"

namespace gpu {

struct CaptureSource;

constexpr uint32_t kQuerySlots = 4096;  // occlusion query numbers wrap at this

// A title can opt into a full-height world pass with tile-local lighting and effects.
struct WorldLayout {
    Rect upper, lower;
    uint32_t surface, color, depth;
    bool (*coordinates)(const State&, const ShaderInfo&, uint8_t* owned_constants, uint32_t scratch);
    bool (*quad)(const State&, const DrawArgs&, unsigned role, unsigned tile, uint8_t* vertices) = nullptr;
    bool (*lighting)(const State&, State* kept, uint8_t* owned_constants, bool downsample) = nullptr;
    bool (*effect)(const State&, uint8_t* owned_constants, uint32_t scratch, uint32_t depth, int tile) = nullptr;
};
enum class WorldPhase { Original, Upper, Lower, Full, Combined };

struct QueryCounts {
    uint32_t zpass = 0;
    uint32_t zfail = 0;
    uint32_t stencil_fail = 0;
    uint32_t total = 0;
};

enum class QueryStatus { Pending, Ready, Unsupported, Failed };

// what the title's Direct3D hands the renderer: CreateShader and Info on the title's thread, the rest in order on the
// render thread once Threaded wraps it; calls other than Info come one at a time
class Backend {
public:
    virtual ~Backend() = default;
    virtual CaptureSource* MappedCaptures() { return nullptr; }
    // the title's back buffer size, the output window may differ
    virtual bool Init(uint32_t width, uint32_t height) = 0;
    app::DirectVertexBounds DirectVertexBounds() const { return direct_vertex_bounds_; }
    // the title's microcode in host order, kept for the title's life whichever renderer draws it; State::ps may be
    // null for depth only draws
    Shader* CreateShader(ShaderStage stage, const uint32_t* code, size_t dwords);
    const ShaderInfo& Info(const Shader* s) const { return s->info; }
    // each shader CreateShader made, with its HLSL at default options: the renderer sets its ShaderHost
    virtual void Adopt(Shader& /*s*/, const std::string& /*hlsl*/) {}
    virtual void Draw(const State& s, const DrawArgs& a) = 0;
    // count draws in order, which the renderer may record on several threads; get fills draw i, once each, in order.
    // finish, when given, completes draw i's own state on whichever thread draws it, right before it
    using DrawSource = std::function<void(size_t, const State*&, const DrawArgs*&)>;
    using DrawFinish = std::function<void(size_t)>;
    // whether DrawBatch records on several threads now, so gathering draws for it pays
    virtual bool BatchesDraws() const { return false; }
    // The owner may decode the next group into separate storage while workers read this one.
    // Run prepare_next once after all get calls. It reads only immutable shader info from the renderer.
    virtual bool BatchesAhead() const { return false; }
    virtual void DrawBatchAhead(size_t count, const DrawSource& get, const std::function<void()>& prepare_next) {
        DrawBatch(count, get);
        prepare_next();
    }
    // The tile visitor may offer two consecutive groups in one call. The renderer must retain
    // the original boundary wherever a later group's resource preparation must run after the first.
    virtual bool BatchesAdjacentTiles() const { return false; }
    virtual void DrawAdjacentTileGroups(size_t first, size_t count, const DrawSource& get) {
        DrawBatch(first, get);
        DrawBatch(count - first, [&](size_t i, const State*& s, const DrawArgs*& a) { get(first + i, s, a); });
    }
    virtual void DrawBatch(size_t count, const DrawSource& get, const DrawFinish& finish = {}) {
        for (size_t i = 0; i < count; i++) {
            const State* s = nullptr;
            const DrawArgs* a = nullptr;
            get(i, s, a);
            if (finish) finish(i);
            Draw(*s, *a);
        }
    }
    // flags kClear*; rect in the target's pixels, null for the whole target, either within the scissor
    virtual void Clear(const State& s, uint32_t flags, const float color[4], float z, uint32_t stencil,
                       const Rect* rect) = 0;
    virtual void Resolve(const State& s, const ResolveArgs& r) = 0;
    // Adjacent world resolves with no draw between them. Keep their observable order on fallback.
    virtual void ResolvePair(const State& s, const ResolveArgs& depth, const ResolveArgs& color) {
        Resolve(s, depth);
        Resolve(s, color);
    }
    // Queue a complete draw/clear/resolve stream and replay it in order for each predicated tile.
    // False means the wrapper cannot retain the stream; callers must not silently use merged rendering.
    virtual bool BeginTilingReplay(std::span<const Rect> /*tiles*/) { return false; }
    virtual void EndTilingReplay() {}
    virtual const WorldLayout* WorldPath() const { return nullptr; }
    // Called only between joined batches. Original restores ordinary resolve addressing.
    virtual void WorldScratch(WorldPhase, uint32_t /*base*/, uint32_t /*origin_y*/) {}
    // The source can replay the immutable prefix for validation and recording. Each reference is valid
    // for its visitor call. A failed Begin leaves both tiles available for ordinary replay.
    using SharedTileVisitor = std::function<bool(const State&, const DrawArgs&)>;
    using SharedTileDraws = std::function<bool(const SharedTileVisitor&)>;
    // Kept states and their bank data remain valid until this batch visitor returns and workers have joined.
    using SharedTileBatchVisitor = std::function<bool(size_t, const DrawSource&)>;
    using SharedTileBatches = std::function<bool(const SharedTileBatchVisitor&)>;
    virtual bool CanLayerDepthNormal() const { return false; }
    virtual bool CanLayerDepthNormalDraw(const State&, std::span<const Rect, 2>) const { return false; }
    virtual bool BeginLayeredDepthNormal(const State&, std::span<const Rect, 2>, const float[4], float,
                                         uint32_t, size_t, const SharedTileDraws&, const SharedTileBatches&) { return false; }
    // Called after the lower tile's own initial clear. On failure its original prefix still runs.
    virtual bool RestoreLayeredDepthNormal(const State&) { return false; }
    virtual void EndLayeredDepthNormal() {}
    // the title copies a texture through guest memory, which holds no resolve the renderer keeps; with no destination
    // the title's CPU reads src from now on, so resolves to it land in guest memory
    virtual void Copy(const CopyArgs&) {}
    // front: the frame buffer's texture fetch constant, host order
    virtual void Present(const uint32_t front[6]) = 0;
    virtual void SetGammaRamp(const GammaRamp&) {}
    // occlusion: pixels passing between Begin and End, false while the GPU is not past them; the caller numbers them
    virtual void BeginQuery(uint32_t query) = 0;
    virtual void EndQuery(uint32_t query) = 0;
    virtual bool QueryResult(uint32_t query, uint32_t& samples) = 0;
    // Full sample classification, when the renderer can measure every counter for the enclosed draws.
    // IDs are not reduced modulo kQuerySlots. Only Ready writes counts; unsupported draws never invent totals.
    virtual void BeginQueryExtended(uint32_t /*query*/) {}
    virtual void EndQueryExtended(uint32_t /*query*/) {}
    virtual QueryStatus QueryResultExtended(uint32_t /*query*/, QueryCounts& /*counts*/) {
        return QueryStatus::Unsupported;
    }
    // a big endian fence stored at where once the commands before have run, as the GPU writes one; never lowered
    virtual void Signal(uint32_t* where, uint32_t value) { *where = value; }
    // the title waits on a fence: every one signalled so far passes now
    virtual void PassSignals() {}
    // job runs on the renderer after the commands before it, with the fences passed by then; it may read the title's
    // fenced buffers, so a fence wait waits for it
    virtual void Run(std::function<void(Backend&, uint64_t)> job) { job(*this, 0); }
    // the GPU was removed, hung or reset: nothing drawn shows again; any thread
    virtual bool Lost() { return false; }
    // Native ImGui resources are local to the active renderer.
    virtual uint64_t MakeUiTexture(uint32_t, uint32_t, const uint8_t*) { return 0; }
    virtual void QueueUiTextureDelete(uint64_t) {}
protected:
    app::DirectVertexBounds direct_vertex_bounds_ = nullptr;
};

// Host UI only. Create during the UI callback from tightly packed RGBA8.
// The opaque ID survives renderer changes and can be released on any thread.
uint64_t CreateUiTexture(uint32_t width, uint32_t height, const uint8_t* rgba);
void DestroyUiTexture(uint64_t texture);

std::unique_ptr<Backend> CreateBackend();  // Direct3D 12
std::unique_ptr<Backend> CreateD3D11Backend();
std::unique_ptr<Backend> CreateVulkanBackend();
// the renderer a setting gets: always Direct3D 12 with an extension, which is written for it
app::Renderer Renderer(app::Renderer setting);
// Last successfully initialized renderer, distinct from the selection awaiting Present.
app::Renderer ActiveRenderer();
// the GPU has what the renderer needs; checked once, any thread
bool Supported(app::Renderer r);
// each renderer's checks and result, at a run's start
void LogSupport();
// Renderer(setting)'s backend, null for one this build lacks
std::unique_ptr<Backend> CreateRenderer(app::Renderer setting);
// records on the title's thread and runs the renderer on a render thread (threaded.cpp); a present that finds the
// setting naming another renderer swaps to it, and one that fails to start or loses the GPU gives way to the first of
// the others that starts
std::unique_ptr<Backend> Threaded(app::Renderer renderer, bool reuse_tiled_vertices = false,
                                  app::SelectVertexCapture select_vertex_capture = nullptr);
// tells the player no renderer starts on this PC, then quits
[[noreturn]] void NoRenderer();

// F3: save the next frame, every draw and target, under diag::CaptureDir
inline std::atomic<bool> g_capture{false};

}  // namespace gpu
