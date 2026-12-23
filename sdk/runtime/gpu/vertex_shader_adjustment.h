#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

namespace gpu {
// Optional title correction of a translated vertex body, before hashing the source for any backend.
using VertexShaderAdjustment = void (*)(const uint32_t*, size_t, std::string&);
inline std::atomic<VertexShaderAdjustment> g_vertex_shader_adjustment{nullptr};
}  // namespace gpu
