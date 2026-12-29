#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

// Fixed E1a attachment formats and existing PackedStaticVertex/InstanceGpu/MaterialGpu/FrameGpu
// layouts. FrameGpu has an unflipped projection; this pass uses a negative-height viewport.
// The graph owns transient attachments. Device caches own the prepared PSO.
class GBufferPass {
public:
    GBufferPass() = default;
    ~GBufferPass() = default;
    GBufferPass(const GBufferPass&) = delete;
    GBufferPass& operator=(const GBufferPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] GBufferOutputs render(
        RenderContext& ctx,
        const SceneGeometryInputs& inputs,
        rhi::Extent2D extent,
        std::optional<RgTexture> prepassDepth = std::nullopt) const;
    [[nodiscard]] std::expected<GBufferOutputs, core::Error> addToGraph(
        RenderGraph& graph,
        const SceneGeometryInputs& inputs,
        rhi::Extent2D extent,
        std::optional<RgTexture> prepassDepth = std::nullopt) const;
    [[nodiscard]] const MotionVectorSupport& motionVectorSupport() const noexcept {
        return m_motionSupport;
    }
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::PipelineHandle m_motionPipeline{};
    MotionVectorSupport m_motionSupport{};
    PassSamplerSlot m_sampler{};
    std::uint32_t m_maxIndirectDraws = 0u;
    bool m_supportsIndirect = false;
};

} // namespace ar::render
