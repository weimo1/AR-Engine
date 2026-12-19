#pragma once

#include <cstdint>
#include <expected>

#include "passes/lighting/GtaoDepthPass.h"
#include "core/Error.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Handles.h"

namespace ar::render {
class PassPrepareContext;
class RenderGraph;
struct GtaoSettings;
struct GtaoInputs {
    RgTexture depth{};
    RgTexture normal{};
    RgBuffer camera{};
    std::uint64_t bindingEpoch = 0;
};

// Optional view-depth pyramid precedes the two AO stages.
// Autonomous 2-stage Ground Truth Ambient Occlusion pass (E1c):
//   Stage 1 (GtaoMain): spatial horizon-based GTAO in view space (R8Unorm, render_gtao.frag).
//   Stage 2 (GtaoBlur): 5x5 depth/normal-aware bilateral filter (R8Unorm, render_gtao_blur.frag).
// Returns the filtered AO texture (zero passes and zero transient textures when off).
class GtaoPass {
public:
    GtaoPass() = default;
    ~GtaoPass() = default;

    GtaoPass(const GtaoPass&) = delete;
    GtaoPass& operator=(const GtaoPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);

    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const GtaoInputs& inputs, const GtaoSettings& settings) const;

    void release() noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_mipPipeline.valid() && m_mainPipeline.valid() && m_blurPipeline.valid();
    }

private:
    GtaoDepthPass m_depth;
    rhi::PipelineHandle m_mipPipeline{};
    rhi::PipelineHandle m_mainPipeline{};
    rhi::PipelineHandle m_blurPipeline{};
    std::uint64_t m_bindingEpoch = 0u;
};

} // namespace ar::render
