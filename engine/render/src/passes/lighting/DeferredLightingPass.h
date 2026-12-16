#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

struct DeferredLightingInputs {
    GBufferOutputs gbuffer{};
    RgBuffer frame{}, light{};
    RgBuffer localLights{};
    std::uint32_t localLightCount = 0u;
    std::optional<RgTexture> shadow{};
    std::optional<LightingEnvironmentInputs> environment{};
    std::optional<RgTexture> screenSpaceAo{};
    float receiverDepthBias = .0005F;
    float pcfRadiusTexels = 1.F;
    bool debugVisualizeGtao = false;
};

// FrameGpu.view is a rigid camera transform; normal GBuffer values are in view space.
// Graph owns HDR/texture bindings; call release before BindingSystem shutdown.
class DeferredLightingPass {
public:
    DeferredLightingPass() = default;
    DeferredLightingPass(const DeferredLightingPass&) = delete;
    DeferredLightingPass& operator=(const DeferredLightingPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::array<std::uint32_t, 2>> sharedSamplerSlots = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph, const DeferredLightingInputs& inputs, rhi::Extent2D extent) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        rhi::Extent2D extent,
        std::optional<LightingEnvironmentInputs> environment = std::nullopt,
        float receiverDepthBias = .0005F,
        float pcfRadiusTexels = 1.F,
        bool debugVisualizeGtao = false) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    std::array<rhi::BindlessHandle, 2> m_samplers{};
    std::array<std::uint32_t, 2> m_samplerSlots{};
};

} // namespace ar::render
