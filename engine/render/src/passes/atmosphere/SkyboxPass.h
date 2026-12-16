#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "passes/common/FrameBlackboard.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"

namespace ar::render {

struct SkyboxInputs {
    RgTexture hdr{}, depth{}, environment{};
    RgBuffer frame{};
    float intensity = 1.F;
    float rotationRadians = 0.F;
};

// Perspective FrameGpu only. Load preserves foreground HDR; release before BindingSystem closes.
class SkyboxPass {
public:
    SkyboxPass() = default;
    SkyboxPass(const SkyboxPass&) = delete;
    SkyboxPass& operator=(const SkyboxPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot = std::nullopt);
    [[nodiscard]] std::expected<RgTexture, core::Error>
    addToGraph(RenderGraph& graph, const SkyboxInputs& inputs) const;
    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        FrameBlackboard& bb,
        RgTexture environment,
        float intensity = 1.F,
        float rotationRadians = 0.F) const;
    void release(rhi::BindingSystem& binding) noexcept;

private:
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_sampler{};
    std::uint32_t m_samplerSlot = 0u;
};

} // namespace ar::render
