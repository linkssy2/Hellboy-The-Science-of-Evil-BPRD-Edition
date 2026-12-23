#pragma once
#include "gpu/backend.h"

namespace d3d {

// Complete host reads of guest buffers before their owner releases them.
void FinishImmediateReads(uint32_t device);

// For a query whose entire scope is one completed, deferred BeginVertices draw.
using ProbeFilter = bool (*)(const gpu::State&, const gpu::DrawArgs&, uint32_t bytes);
bool MeasureImmediate(uint32_t device, uint32_t query, ProbeFilter accept);
gpu::QueryStatus PollImmediate(uint32_t query, gpu::QueryCounts& counts);

}  // namespace d3d
