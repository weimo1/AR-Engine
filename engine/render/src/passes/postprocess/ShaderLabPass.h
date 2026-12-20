#pragma once

#include <array>
#include <expected>
#include <string>
#include <string_view>

#include "core/Error.h"
#include "params/PostProcessParams.h"
#include "passes/common/RenderContext.h"
#include "render/View.h"
#include "render/graph/SharedSamplerSlots.h"

namespace ar::render {

template <> struct ShaderPushContract<gpu::RenderShaderLabPushParams> {
    using P = gpu::RenderShaderLabPushParams;
    static constexpr std::string_view kDefaultLabel = "ShaderLabPass";
    static constexpr std::array<float, 4> kDefaultDebugColor{0.85F, 0.35F, 0.85F, 1.0F};
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        colorSlot(&P::sourceSlot, "sourceSlot", rhi::Format::Rgba16Float, false),
        samplerSlot(&P::samplerSlot, "samplerSlot"),
    }};

    static std::string summarizePush(const P& push) {
        return "out=" + std::to_string(push.outputWidth) + "x" + std::to_string(push.outputHeight);
    }
};

// Interactive Shader Lab HDR experiment pass (P1.3). Executes between HDR lighting/skybox and Bloom
// when ViewConfig::postProcess.shaderLab.enabled is true; zero passes when disabled.
class ShaderLabPass {
public:
    ShaderLabPass() = default;
    ~ShaderLabPass() = default;

    ShaderLabPass(const ShaderLabPass&) = delete;
    ShaderLabPass& operator=(const ShaderLabPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] Texture render(
        RenderContext& ctx,
        Texture hdrSource,
        TextureTarget& outputTarget,
        const ShaderLabParams& params,
        std::uint32_t samplerSlot) const;

    // Overwrites an explicit caller-owned HDR target.
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdrSource,
        RgTexture outputTarget,
        const ShaderLabParams& params,
        const SharedSamplerSlots& frameSamplers = {}) const;

    // Allocates a new RGBA16F output matching hdrSource when enabled; returns hdrSource untouched
    // when disabled (zero graph passes).
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdrSource,
        const ShaderLabParams& params,
        const SharedSamplerSlots& frameSamplers) const;

    void release() noexcept {
        m_lab.reset();
        m_samplers = {};
    }

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_lab.valid();
    }

private:
    FullscreenProgram<gpu::RenderShaderLabPushParams> m_lab{};
    SharedSamplerSlots m_samplers{};
};

} // namespace ar::render
