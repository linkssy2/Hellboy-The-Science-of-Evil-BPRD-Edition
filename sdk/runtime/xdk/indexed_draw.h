#pragma once
#include <atomic>
#include <cstdint>
#include <vector>

namespace gpu { struct State; struct DrawArgs; }

namespace xdk {
// Optional title filter for indexed submissions. Preserve pending device loads.
using SkipIndexedDraw = bool (*)(uint32_t caller, uint32_t primitive, uint32_t baseVertex, uint32_t startIndex,
                                 uint32_t count);
inline std::atomic<SkipIndexedDraw> g_skip_indexed_draw{nullptr};
// A title may retain the complete CPU buffer address when the fetch constant
// has only its physical bits. False selects ordinary mapping. A handled
// stream with no data is invalid and must not alias an unrelated buffer.
using VertexSource = bool (*)(uint32_t device, uint32_t stream, uint32_t fetch, uint32_t size,
                              const uint8_t*& data);
inline std::atomic<VertexSource> g_vertex_source{nullptr};
// Called only for completed immediate BeginVertices submissions. A replacement
// must be a same-size, draw-local copy. Never write to the guest vertex room.
using WorldGlow = bool (*)(uint32_t caller, const gpu::State&, const gpu::DrawArgs&,
                            const uint8_t*, uint32_t, std::vector<uint8_t>&) noexcept;
inline std::atomic<WorldGlow> g_world_glow{nullptr};
}  // namespace xdk
