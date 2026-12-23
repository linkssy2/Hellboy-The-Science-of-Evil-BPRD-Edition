#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <thread>

#include "common/shader_recipes.h"
#include "common/movie_shader.h"
#include "core/log.h"
#include "gpu/compiler.h"
#include "xex/xex.h"

namespace hellboy {
namespace {
using namespace warmup;
using gpu::ShaderStage;
using gpu::ShaderTarget;
using Bytes = std::vector<uint8_t>;

struct Program {
    ShaderStage stage;
    std::vector<uint32_t> code;
};

// The launcher stages only the two verified inputs and a private copy of
// existing caches. A direct invocation with no inputs must never start a game.
bool ReadPrograms(const std::filesystem::path& dir, std::vector<Program>& programs) {
    std::vector<uint32_t> data(kMaterialBytes / 4);
    std::ifstream materials(dir / "materials.bin", std::ios::binary);
    if (!materials.read(reinterpret_cast<char*>(data.data()), kMaterialBytes) || materials.peek() != EOF ||
        gpu::Hash64(data.data(), kMaterialBytes) != kMaterialHash) return false;
    for (size_t i = 0; i < data.size();) {
        if (data.size() - i < 2) return false;
        const uint32_t stage = data[i++], words = data[i++];
        if (stage > 1 || !words || words % 3 || words > data.size() - i) return false;
        programs.push_back({ShaderStage(stage), {data.begin() + i, data.begin() + i + words}});
        i += words;
    }
    const size_t first_embedded = programs.size();
    if (first_embedded != 907) return false;
    Bytes file(15642624);
    std::ifstream xex(dir / "default.xex", std::ios::binary);
    if (!xex.read(reinterpret_cast<char*>(file.data()), file.size()) || xex.peek() != EOF ||
        gpu::Hash64(file.data(), file.size()) != 0x8daf9343e056a87fULL) return false;
    xex::Image image;
    std::string error;
    if (!image.Load(file, error)) {
        LOGE("Shader preparation: %s", error.c_str());
        return false;
    }
    for (const auto& src : kEmbedded) {
        const auto va = image.base + src.offset;
        if (!image.Contains(va, src.words * 4)) return false;
        auto& code = programs.emplace_back(Program{ShaderStage(src.stage), {}}).code;
        for (uint32_t i = 0; i < src.words; ++i) code.push_back(image.U32(va + 4 * i));
        if (gpu::Hash64(code.data(), code.size() * 4) != src.hash) return false;
    }
    for (const auto& src : kMovie) {
        const auto va = image.base + src.offset;
        if (!image.Contains(va, src.size) || gpu::Hash64(image.Ptr(va), src.size) != src.source_hash) return false;
        auto& code = programs.emplace_back(Program{ShaderStage(src.stage), {}}).code;
        if (src.stage == uint32_t(ShaderStage::Vertex)) {
            // The movie's passthrough VS reads POSITION as xyzw instead of xyz1.
            code = programs[first_embedded].code;
            code.at(10) = (code.at(10) & ~0xfffu) | (1u << 3) | (2u << 6) | (3u << 9);
        } else {
            code = MoviePixel({reinterpret_cast<const char*>(image.Ptr(va)), src.size});
        }
        if (code.size() != src.words || gpu::Hash64(code.data(), code.size() * 4) != src.hash) return false;
    }
    return true;
}

bool Compile(const Program& program, const Variant& variant, Bytes& dxil) {
    const bool vertex = program.stage == ShaderStage::Vertex;
#ifdef _WIN32
    for (auto target : {ShaderTarget::Dxil, ShaderTarget::Dxbc, ShaderTarget::Spirv}) {
#else
    for (auto target : {ShaderTarget::Spirv}) {
#endif
        gpu::ShaderOptions options;
        options.alpha_test = variant.alpha_test;
        options.vpos_reg = variant.vpos;
        options.sampler_heap = target == ShaderTarget::Dxil;
        gpu::ShaderInfo info;
        auto hlsl = gpu::TranslateShader(program.stage, program.code.data(), program.code.size(), options, info, target);
        auto profile = target == ShaderTarget::Dxbc ? (vertex ? L"vs_5_0" : L"ps_5_0")
                                                    : (vertex ? L"vs_6_0" : L"ps_6_0");
        Bytes code;
        if (info.unknown || info.memexport || !gpu::CompileHlsl(hlsl, profile, code, target)) return false;
        if (target == ShaderTarget::Dxil) dxil = std::move(code);
    }
    return true;
}
}  // namespace

int PrepareShaders(const std::filesystem::path& dir) {
    LOGR("Hellboy shader preparation v1");
    std::vector<Program> programs;
    if (!ReadPrograms(dir, programs)) {
        LOGE("Missing or incompatible shader source. Run the launcher's shader setup.");
        return 1;
    }
    std::vector<Variant> jobs;
    for (size_t i = 0; i < programs.size(); ++i) jobs.push_back({i, -1, false});
    jobs.insert(jobs.end(), std::begin(kVariants), std::end(kVariants));
    std::vector<Bytes> dxil(jobs.size());
    std::atomic<size_t> next{}, done{};
    std::atomic<bool> failed{};
    std::vector<std::thread> workers;
    const auto count = std::clamp(std::thread::hardware_concurrency(), 1u, 6u);
    for (unsigned n = 0; n < count; ++n) workers.emplace_back([&] {
        while (!failed) {
            const size_t i = next++;
            if (i >= jobs.size()) break;
            if (!Compile(programs.at(jobs[i].source), jobs[i], dxil[i])) {
                LOGE("Shader variant %zu failed", i);
                failed = true;
                break;
            }
            if (++done % 16 == 0) {
                LOGR("Compiled %zu/%zu", done.load(), jobs.size());
                logx::Flush();
            }
        }
    });
    for (auto& worker : workers) worker.join();
#ifndef _WIN32
    if (failed || !gpu::PrepareVulkanPassShaders() || !gpu::VerifyShaderCaches()) return 1;
    LOGR("Compiled %zu/%zu and verified Vulkan cache", jobs.size(), jobs.size());
    logx::Flush();
#else
    if (failed || !gpu::PrepareD3D11PassShaders() || !gpu::PrepareD3D12PassShaders() ||
        !gpu::PrepareVulkanPassShaders() || !gpu::VerifyShaderCaches()) return 1;
    LOGR("Compiled %zu/%zu and verified all three caches", jobs.size(), jobs.size());
    logx::Flush();
    std::vector<gpu::PipelineInput> pipelines;
    for (const auto& recipe : kDraws) {
        std::span<const uint8_t> ps;
        if (recipe.ps >= 0) ps = dxil.at(recipe.ps);
        pipelines.push_back({dxil.at(recipe.vs), ps, kStates[recipe.state]});
    }
    if (!gpu::PrepareD3D12Pipelines(pipelines)) {
        LOGR("D3D12 pipeline preparation unavailable. Runtime creation remains enabled.");
        return 2;
    }
#endif
    return 0;
}
}  // namespace hellboy
