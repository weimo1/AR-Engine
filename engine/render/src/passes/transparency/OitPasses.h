#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "passes/common/EffectPass.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/SharedSamplerSlots.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Capabilities.h"
#include "rhi/Handles.h"
#include "rhi/Pipeline.h"
#include "rhi/Types.h"

namespace ar::render {

[[nodiscard]] OitSupport evaluateOitSupport(const rhi::DeviceCaps& caps);

struct OitAccumInputs {
    RgTexture depth{};
    SceneGeometryInputs geometry{};
    // Synchronously frozen into RenderGraph frame arena during addToGraph(); callers may mutate or
    // destroy their backing container immediately after addToGraph() returns.
    std::span<const TransparentDraw> draws{};
    RgBuffer light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<LightingEnvironmentInputs> environment{};
    float receiverDepthBias = 0.0005F;
    float pcfRadiusTexels = 1.F;
};

struct OitAccumOutputs {
    RgTexture accum{};
    RgTexture revealage{};
};

// Weighted Blended OIT accumulation pass (T111, McGuire & Bavoil 2013):
// - Creates transient RGBA16F Accum (clear 0, ONE/ONE) and R16F Revealage (clear 1,
//   ZERO/ONE_MINUS_SRC_COLOR) only when visible Blend draws are non-empty.
// - Reads opaque/mask depth strictly read-only via readDepthAttachment (StoreOp::None, Reverse-Z).
// - Reuses render_scene_transparent.vert and shaders/common/transparent_surface.glsl verbatim.
class OitAccumulationPass {
public:
    OitAccumulationPass() = default;
    ~OitAccumulationPass() = default;
    OitAccumulationPass(const OitAccumulationPass&) = delete;
    OitAccumulationPass& operator=(const OitAccumulationPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<OitAccumOutputs, core::Error>
    addToGraph(RenderGraph& graph, const OitAccumInputs& inputs) const;
    [[nodiscard]] std::expected<OitAccumOutputs, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        const SceneGeometryInputs& geometry,
        std::span<const TransparentDraw> draws,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = 0.0005F,
        float pcfRadiusTexels = 1.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    std::array<rhi::PipelineHandle, 3> m_pipelines{};
    std::array<rhi::BindlessHandle, 3> m_samplers{};
    std::array<std::uint32_t, 3> m_samplerSlots{};
};

// Weighted Blended OIT fullscreen composite pass (T111):
// - Reads transient Accum (RGBA16F) and Revealage (R16F), discards empty pixels, and blends
//   premultiplied (accum.rgb / max(accum.a, eps)) * (1 - revealage) onto loaded HDR scene color.
class OitCompositePass : public FullscreenEffectPass {
public:
    OitCompositePass() = default;
    ~OitCompositePass() override = default;
    OitCompositePass(const OitCompositePass&) = delete;
    OitCompositePass& operator=(const OitCompositePass&) = delete;

    [[nodiscard]] std::string_view name() const noexcept override {
        return "OitComposite";
    }
    [[nodiscard]] std::string_view fragmentShader() const noexcept override {
        return "render_oit_composite.frag";
    }
    [[nodiscard]] rhi::Format outputFormat() const noexcept override {
        return rhi::Format::Rgba16Float;
    }
    [[nodiscard]] rhi::BlendState blendState() const noexcept override {
        return rhi::BlendState{
            true,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcAlpha,
            rhi::BlendOp::Add,
            rhi::BlendFactor::One,
            rhi::BlendFactor::OneMinusSrcAlpha,
            rhi::BlendOp::Add,
            0xFu};
    }

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdr,
        RgTexture accum,
        RgTexture revealage,
        const SharedSamplerSlots& frameSamplers = {}) const;
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb) const;
};

} // namespace ar::render
