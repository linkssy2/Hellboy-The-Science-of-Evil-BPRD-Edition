#pragma once
#include "gpu/backend.h"

#include <cfloat>
#include <cstdio>

namespace gpu {

// Use original shader code across APIs and compiler variants. Leave guest registers intact.
inline void AdjustOpaqueAlpha(const State& s, const DrawArgs& a, uint32_t count, DrawConstants& c) {
    if (c.alpha_func == 6 && c.alpha_ref == 1.0f && a.prim == kPrimTriangleList &&
        app::kGame.opaque_alpha_roundoff && s.vs && s.ps &&
        app::kGame.opaque_alpha_roundoff(s.vs->hash, s.ps->hash, count)) {
        c.alpha_ref -= 2 * FLT_EPSILON;
    }
}

inline void CaptureOpaqueAlpha(FILE* out, const State& s, const DrawConstants& c) {
    if (c.alpha_ref == s.RegF(kRbAlphaRef) || !s.vs || !s.ps) return;
    std::fprintf(out, "     host alpha ref %.9g\n", c.alpha_ref);
    std::fprintf(out, "     guest shaders vs %016llx ps %016llx\n",
                 static_cast<unsigned long long>(s.vs->hash), static_cast<unsigned long long>(s.ps->hash));
}

}  // namespace gpu
