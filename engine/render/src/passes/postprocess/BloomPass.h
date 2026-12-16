#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/View.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

struct BloomPassOutputs {
    RgTexture bloom{};
    std::uint32_t mipLevels = 0u;
};

// Autonomous HDR multi-mip Bloom pass (Jimenez 13-tap Karis prefilter + downsample + 3x3 tent
// additive upsample). Zero passes and zero transient images are created when disabled.
class BloomPass {
public:
    BloomPass() = default;
    ~BloomPass() = default;

    BloomPass(const BloomPass&) = delete;
    BloomPass& operator=(const BloomPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, RgTexture hdrSource, const PostProcessSettings& settings) const;

    [[nodiscard]] std::expected<BloomPassOutputs, core::Error>
    addToGraph(RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] static std::uint32_t
    computeMipCount(rhi::Extent2D hdrExtent, std::uint32_t requestedMips) noexcept;

private:
    rhi::PipelineHandle m_downPipeline{};
    rhi::PipelineHandle m_upPipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
    std::uint64_t m_bindingEpoch = 0u;
};

} // namespace ar::render
