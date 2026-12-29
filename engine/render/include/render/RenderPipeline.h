#pragma once

#include <cstdint>
#include <expected>
#include <memory>

#include "core/Error.h"
#include "render/frame/RenderPipelineTypes.h"
#include "rhi/Types.h"

namespace ar::rhi {
class BindingSystem;
} // namespace ar::rhi

namespace ar::render {

class PassPrepareContext;
class RenderGraph;

// Composition root for scene + display + overlay passes.
// Format-independent scene passes and shared Bindless samplers are prepared ONCE across all output
// formats; only DisplayPass, FxaaPass and OverlayPass PSOs are cached per output format.
class RenderPipeline {
public:
    RenderPipeline();
    ~RenderPipeline();
    RenderPipeline(const RenderPipeline&) = delete;
    RenderPipeline& operator=(const RenderPipeline&) = delete;
    RenderPipeline(RenderPipeline&&) = delete;
    RenderPipeline& operator=(RenderPipeline&&) = delete;

    // Idempotent cold preparation for `outputFormat`. Prepares the format-independent scene core
    // and shared samplers once, then prepares only Display/FXAA/Overlay for `outputFormat`.
    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& context, rhi::Format outputFormat);

    [[nodiscard]] bool isOutputPrepared(rhi::Format format) const noexcept;
    [[nodiscard]] bool supportsIndirect() const noexcept;
    [[nodiscard]] std::uint32_t maxDrawIndirectCount() const noexcept;
    [[nodiscard]] const OitSupport& oitSupport() const noexcept;
    [[nodiscard]] const GtaoDepthComputeSupport& gtaoDepthComputeSupport() const noexcept;
    [[nodiscard]] const GtaoComputeSupport& gtaoComputeSupport() const noexcept;
    [[nodiscard]] const GtaoComputeSupport& gtaoTemporalSupport() const noexcept;
    [[nodiscard]] const MotionVectorSupport& motionVectorSupport() const noexcept;
    [[nodiscard]] const TaaSupport& taaSupport() const noexcept;
    [[nodiscard]] const SharpenSupport& sharpenSupport() const noexcept;
    [[nodiscard]] const HzbSupport& hzbSupport() const noexcept;

    [[nodiscard]] std::expected<RenderPipelineOutputs, core::Error> addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        const RenderPipelineInputs& inputs,
        RgTexture output);

    // Overlay-only composite path (e.g. EditorViewport UI composition onto Swapchain, including
    // 0x0 collapsed viewports where no 3D scene pass runs).
    [[nodiscard]] std::expected<RgTexture, core::Error> addOverlayToGraph(
        RenderGraph& graph,
        const RenderOutputTarget& target,
        const OverlayPassInputs& overlay,
        RgTexture output) const;

    void release(rhi::BindingSystem& binding) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::render
