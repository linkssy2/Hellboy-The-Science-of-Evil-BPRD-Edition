#pragma once
#include "app/app.h"

namespace hellboy {
void UpdateView(uint32_t fovPercent);
app::DrawPlacement DrawPlacement(const gpu::State& state, const gpu::DrawArgs& draw,
                                 uint32_t width, uint32_t height);
}
