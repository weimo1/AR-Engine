#pragma once

#include <array>
#include <expected>
#include <string_view>

#include "core/Error.h"
#include "passes/common/EffectPass.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/graph/SharedSamplerSlots.h"
#include "render/View.h"
#include "rhi/Types.h"

namespace ar::render {

// Interactive Shader Lab HDR experiment pass (P1.3). Executes between HDR lighting/skybox and Bloom
// when ViewConfig::postProcess.shaderLab.enabled is true; zero passes when disabled.
class ShaderLabPass final : public FullscreenEffectPass {
public:
    ShaderLabPass() = default;
    ~ShaderLabPass() override = default;

    ShaderLabPass(const ShaderLabPass&) = delete;
    ShaderLabPass& operator=(const ShaderLabPass&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override {
        return "ShaderLabPass";
    }
    [[nodiscard]] std::string_view fragmentShader() const noexcept override {
        return "render_shader_lab.frag";
    }
    [[nodiscard]] rhi::Format outputFormat() const noexcept override {
        return rhi::Format::Rgba16Float;
    }
    [[nodiscard]] std::array<float, 4> debugColor() const noexcept override {
        return {0.85F, 0.35F, 0.85F, 1.0F};
    }

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdrSource,
        RgTexture outputTarget,
        const ShaderLabParams& params,
        const SharedSamplerSlots& frameSamplers = {}) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdrSource,
        const ShaderLabParams& params,
        const SharedSamplerSlots& frameSamplers) const;
};

} // namespace ar::render
