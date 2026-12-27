#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "params/TransparencyParams.h"
#include "passes/common/FrameBlackboard.h"
#include "passes/common/RenderContext.h"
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

template <> struct ShaderPushContract<gpu::RenderOitCompositePushParams> {
    using P = gpu::RenderOitCompositePushParams;
    static constexpr std::string_view kDefaultLabel = "OitComposite";
    static constexpr FullscreenWriteMode kDefaultWriteMode = FullscreenWriteMode::PreserveBlend;
    static constexpr std::array<ShaderSlotSpec<P>, 2> kSlots = {{
        colorSlot(&P::accumSlot, "accumSlot", rhi::Format::Rgba16Float, false),
        colorSlot(&P::revealageSlot, "revealageSlot", rhi::Format::R16Float, false),
    }};
};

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
    std::optional<RgBuffer> shadowCascades{};
    std::uint32_t shadowCascadeCount = 1u;
    bool visualizeCascades = false;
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
class OitCompositePass {
public:
    OitCompositePass() = default;
    ~OitCompositePass() = default;
    OitCompositePass(const OitCompositePass&) = delete;
    OitCompositePass& operator=(const OitCompositePass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] Texture
    render(RenderContext& ctx, TextureTarget& hdrTarget, Texture accum, Texture revealage) const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        RgTexture hdr,
        RgTexture accum,
        RgTexture revealage,
        const SharedSamplerSlots& frameSamplers = {}) const;
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb) const;

    void release() noexcept {
        m_composite.reset();
        m_bindingEpoch = 0u;
    }

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_composite.valid();
    }

private:
    FullscreenProgram<gpu::RenderOitCompositePushParams> m_composite{};
    std::uint64_t m_bindingEpoch = 0u;
};

} // namespace ar::render
