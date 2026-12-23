#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"

namespace gpu {
bool Supported(app::Renderer r) { return r == app::Renderer::Vulkan; }
void LogSupport() { LOGR("Native Linux renderer requires Vulkan 1.3"); }
app::Renderer Renderer(app::Renderer) { return app::Renderer::Vulkan; }
std::unique_ptr<Backend> CreateRenderer(app::Renderer) { return CreateVulkanBackend(); }
void NoRenderer() {
    LOGE("Vulkan startup failed. Check the preceding driver and shader compiler messages.");
    kernel::Shutdown(1);
}
}  // namespace gpu
