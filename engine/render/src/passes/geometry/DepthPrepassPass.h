#pragma once

#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>

#include "core/Error.h"
#include "passes/common/FullscreenPass.h"
#include "passes/common/RenderContext.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

// Independent main-view Reverse-Z Depth Prepass (T141).
// Guarantees depth invariance with GBufferPass:
//   - Shares PackedStaticVertex (position + uv), GeometryDrawPlan, negative-height viewport,
//     CullMode::None, Reverse-Z Clear 0.0, and GreaterOrEqual compare op.
//   - Shares common/material_alpha.glsl::arEvaluateAlphaMaskDiscard so OPAQUE skips texture
//     sampling while MASK matches GBuffer UV/LOD/factor/cutoff exactly.
//   - Never reuses directional Standard-Z ShadowPass; BLEND lives in the separate transparent
//   bucket.
class DepthPrepassPass {
public:
    DepthPrepassPass() = default;
    ~DepthPrepassPass() = default;
    DepthPrepassPass(const DepthPrepassPass&) = delete;
    DepthPrepassPass& operator=(const DepthPrepassPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);

    [[nodiscard]] RgTexture render(
        RenderContext& ctx,
        const SceneGeometryInputs& inputs,
        rhi::Extent2D extent,
        std::string_view passLabel = "DepthPrepass") const;

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const SceneGeometryInputs& inputs,
        rhi::Extent2D extent,
        std::string_view passLabel = "DepthPrepass") const;

    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    PassSamplerSlot m_sampler{};
    std::uint32_t m_maxIndirectDraws = 0u;
    bool m_supportsIndirect = false;
};

} // namespace ar::render
