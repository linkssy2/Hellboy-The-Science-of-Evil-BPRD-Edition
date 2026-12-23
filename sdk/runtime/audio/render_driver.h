#pragma once
struct PPCContext;

namespace audio {
void EnsureMixer();
void MixRenderClients(PPCContext& ctx, float* interleaved);
}  // namespace audio
