#pragma once
#include "app/app.h"
#include "gpu/state.h"
#include <atomic>

namespace gpu {

// Snapshot once per frame. D3D12 may record independent draws on worker lanes.
class Presentation {
    float aspect_ = app::kOriginalAspect;
    std::atomic<bool> video_{false};

    // Match HostRect's pixel-center rule on all three renderers.
    static int Edge(float x) { return int(std::ceil(x - .5f)); }

public:
    void BeginFrame() {
        aspect_ = app::RefreshPresentationAspect();
        video_.store(false, std::memory_order_relaxed);
    }

    // Inset the title's original canvas before the final image is widened.
    // Horizontal clipping follows the same transform, including partial scissors.
    template<class Rect>
    void PlaceDraw(const State& s, const DrawArgs& args, uint32_t w, uint32_t h,
                   float& x, float& width, Rect& clip) {
        if (aspect_ == app::kOriginalAspect || !app::kGame.draw_placement) return;
        const auto placement = app::kGame.draw_placement(s, args, w, h);
        if (placement == app::DrawPlacement::World) return;
        if (placement == app::DrawPlacement::FullscreenVideo) video_.store(true, std::memory_order_relaxed);
        const float scale = app::kOriginalAspect / aspect_;
        const float inset = (width - width * scale) * .5f;
        x = inset;
        width *= scale;
        clip.left = Edge(inset + clip.left * scale);
        clip.right = Edge(inset + clip.right * scale);
    }

    template<class Rect>
    app::Viewport Frame(float width, float height, Rect& clip) const {
        auto frame = app::FitAspect(width, height, aspect_);
        if (video_.load(std::memory_order_relaxed)) {
            // Leave the freshly cleared swap image black outside a full movie.
            const float half = frame.height * app::kOriginalAspect * .5f;
            clip.left = Edge(width * .5f - half);
            clip.right = Edge(width * .5f + half);
        }
        return frame;
    }
};

}  // namespace gpu
