#pragma once

#include <cstdint>
#include <expected>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/View.h"
#include "rhi/Handles.h"

namespace ar::render {

// Autonomous 2-stage Ground Truth Ambient Occlusion pass (E1c):
//   Stage 1 (GtaoMain): spatial horizon-based GTAO in view space (R8Unorm, render_gtao.frag).
//   Stage 2 (GtaoBlur): 5x5 depth/normal-aware bilateral filter (R8Unorm, render_gtao_blur.frag).
// Inputs: FrameBlackboard::gbuffer.{depth, normal} + FrameBlackboard::frameCameraUbo.
// Output: FrameBlackboard::post.screenSpaceAo (zero passes and zero transient textures when off).
class GtaoPass {
public:
    GtaoPass() = default;
    ~GtaoPass() = default;

    GtaoPass(const GtaoPass&) = delete;
    GtaoPass& operator=(const GtaoPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const;

    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_mainPipeline.valid() && m_blurPipeline.valid();
    }

private:
    rhi::PipelineHandle m_mainPipeline{};
    rhi::PipelineHandle m_blurPipeline{};
    std::uint64_t m_bindingEpoch = 0u;
};

} // namespace ar::render
