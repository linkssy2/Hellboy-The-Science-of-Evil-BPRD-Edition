#pragma once
#include "app/app.h"
#include "core/log.h"
#include "gpu/backend_common.h"
#include "gpu/compiler.h"
#include "gpu/ext.h"
#include "gpu/shader_object.h"
#include "gpu/variant_warmup.h"
#include <chrono>
#include <cstdlib>

namespace gpu {

// Shader recipes carry no guest code. Compile with the current backend's bindings
// and retain the full source for exact matching when a guest shader is created.
class PortableWarmup {
    struct Entry {
        ShaderStage stage;
        ShaderOptions options;
        std::vector<uint32_t> source;
        ShaderInfo info;
        std::vector<uint8_t> bytes;
        bool Matches(ShaderStage type, const ShaderOptions& opt, const uint32_t* code, size_t words) const {
            return stage == type && !std::memcmp(&options, &opt, sizeof(opt)) &&
                   source.size() == words && !std::memcmp(source.data(), code, words * sizeof(uint32_t));
        }
    };
    std::unordered_multimap<uint64_t, Entry> entries_;
    size_t used_ = 0;

public:
    void Prepare(WorkPool& pool, ShaderTarget target) {
        const char* flag = std::getenv("XEX_PREWARM_SHADERS");
        if ((flag && !std::strcmp(flag, "0")) || g_extension || g_shader_hooks ||
            !app::kGame.seed_shader_variants || !app::kGame.prewarm_shader_archives) return;
        auto start = std::chrono::steady_clock::now();
        try {
            VariantWarmup recipes;
            app::kGame.seed_shader_variants(recipes);
            if (!recipes.Count()) return;
            std::vector<Entry*> jobs;
            app::kGame.prewarm_shader_archives([&](bool vertex, const uint32_t* code, size_t words) {
                if (!code || !words || words > UINT32_MAX / sizeof(uint32_t)) return;
                auto stage = vertex ? ShaderStage::Vertex : ShaderStage::Pixel;
                const uint64_t hash = Hash64(code, words * sizeof(uint32_t));
                recipes.ForShader(hash, stage, words, [&](ShaderOptions opt) {
                    opt.sampler_heap = false;
                    if (opt.vpos_reg >= 0) opt.vpos_reg &= ~kLocalVpos;
                    auto key = Hash64(&opt, sizeof(opt), hash);
                    auto [it, end] = entries_.equal_range(key);
                    for (; it != end; ++it)
                        if (it->second.Matches(stage, opt, code, words)) return;
                    Entry entry{stage, opt, {code, code + words}, {}, {}};
                    jobs.push_back(&entries_.emplace(key, std::move(entry))->second);
                });
            });
            pool.Run(jobs.size(), [&](size_t i) {
                auto& e = *jobs[i];
                try {
                    auto hlsl = TranslateShader(e.stage, e.source.data(), e.source.size(), e.options, e.info, target);
                    bool vs = e.stage == ShaderStage::Vertex;
                    auto profile = target == ShaderTarget::Dxbc ? (vs ? L"vs_5_0" : L"ps_5_0") :
                                                                  (vs ? L"vs_6_0" : L"ps_6_0");
                    if (!CompileHlsl(hlsl, profile, e.bytes, target)) e.bytes.clear();
                } catch (const std::bad_alloc&) { e.bytes.clear(); }
            });
            std::erase_if(entries_, [](auto& item) { return item.second.bytes.empty(); });
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-start);
            LOGR("%s: prepared %zu/%zu archived shader variants in %lld ms",
                 target == ShaderTarget::Dxbc ? "D3D11" : "Vulkan", entries_.size(), jobs.size(), (long long)ms.count());
        } catch (const std::bad_alloc&) {
            entries_.clear();
            LOGR("Shader warmup allocation failed, deferring compilation to first use");
        }
    }

    bool Take(const Shader& shader, const ShaderOptions& opt, uint64_t key,
              ShaderInfo& info, std::vector<uint8_t>& bytes) {
        auto [it, end] = entries_.equal_range(key);
        for (; it != end; ++it) {
            auto& e = it->second;
            if (!e.Matches(shader.stage, opt, shader.code.data(), shader.code.size())) continue;
            info = std::move(e.info);
            bytes = std::move(e.bytes);
            entries_.erase(it);
            if (++used_ == 1 || used_ % 32 == 0) LOGR("Adopted %zu prepared shader variants", used_);
            return true;
        }
        return false;
    }
};

} // namespace gpu
