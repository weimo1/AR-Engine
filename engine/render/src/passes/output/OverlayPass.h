#pragma once

#include <cstdint>
#include <expected>
#include <optional>

#include "core/Error.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Binding.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::render {

// Autonomous engine-agnostic UI / offscreen viewport compositing pass.
// Samples all declared UI/viewport textures through RenderGraph access tokens (zero hardcoded
// physical heap/set slots, dual-bit sRGB decoding to avoid double-gamma on sRGB swapchains).
class OverlayPass {
public:
    OverlayPass() = default;
    ~OverlayPass() = default;

    OverlayPass(const OverlayPass&) = delete;
    OverlayPass& operator=(const OverlayPass&) = delete;

    [[nodiscard]] std::expected<void, core::Error> prepare(
        PassPrepareContext& ctx,
        rhi::Format outputFormat,
        std::optional<std::uint32_t> sharedLinearSamplerSlot = std::nullopt);

    [[nodiscard]] std::expected<RgTexture, core::Error> addToGraph(
        RenderGraph& graph,
        const OverlayPassInputs& inputs,
        RgTexture outputTarget,
        bool clearOutput,
        bool targetIsSrgb) const;

    void release(rhi::BindingSystem& binding) noexcept;

    [[nodiscard]] bool isPrepared() const noexcept {
        return m_pipeline.valid() && m_linearSamplerSlot != 0u;
    }

private:
    rhi::Format m_preparedFormat = rhi::Format::Undefined;
    rhi::PipelineHandle m_pipeline{};
    rhi::BindlessHandle m_linearSamplerBinding{};
    std::uint32_t m_linearSamplerSlot = 0u;
};

} // namespace ar::render
