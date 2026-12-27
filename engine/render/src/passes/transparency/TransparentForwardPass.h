#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"

namespace ar::render {

struct TransparentForwardInputs {
    RgTexture hdr{};
    RgTexture depth{};
    SceneGeometryInputs geometry{};
    // Synchronously frozen into RenderGraph frame arena during addToGraph(); callers may mutate or
    // destroy their backing container immediately after addToGraph() returns.
    std::span<const TransparentDraw> sortedDraws{};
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
    // Optional TA-08 Sorted transparency reactive mask (R8Unorm coverage a + (1-a)*old).
    bool outputReactiveMask = false;
    RgTexture* outReactiveMask = nullptr;
};

// Sorted forward transparency pass (T110):
// - Reads opaque/mask depth strictly read-only via readDepthAttachment (StoreOp::None, Reverse-Z).
// - Outputs premultiplied linear HDR onto loaded HDR scene color (ONE / ONE_MINUS_SRC_ALPHA).
// - Shares world-space surface/lighting/shadow/IBL/local-light shaders with Deferred and T111 OIT.
// - Preserves strict far-to-near draw order, switching PSO only between differing adjacent draws.
class TransparentForwardPass {
public:
    TransparentForwardPass() = default;
    ~TransparentForwardPass() = default;
    TransparentForwardPass(const TransparentForwardPass&) = delete;
    TransparentForwardPass& operator=(const TransparentForwardPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 3>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const TransparentForwardInputs& inputs) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        const SceneGeometryInputs& geometry,
        std::span<const TransparentDraw> sortedDraws,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = 0.0005F,
        float pcfRadiusTexels = 1.F,
        bool outputReactiveMask = false) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    std::array<rhi::PipelineHandle, 3> m_pipelines{};
    std::array<rhi::PipelineHandle, 3> m_reactivePipelines{};
    std::array<rhi::BindlessHandle, 3> m_samplers{};
    std::array<std::uint32_t, 3> m_samplerSlots{};
};

} // namespace ar::render
