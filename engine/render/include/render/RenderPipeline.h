#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>

#include "render/RenderPasses.h"
#include "render/ScenePasses.h"

namespace ar::render {

struct RenderPipelineInputs {
    SceneGeometryInputs geometry{};
    RgBuffer light{};
    std::optional<SceneGeometryInputs> shadowCasters{};
    RgBuffer shadowFrame{};
    DirectionalShadowView shadowView{};
    std::optional<LightingEnvironmentInputs> environment{};
    std::optional<RgTexture> skybox{};
    float environmentIntensity = 1.F;
    float environmentRotation = 0.F;
    std::optional<OverlayPassInputs> overlay{};
};

struct RenderPipelineOutputs {
    GBufferOutputs gbuffer{};
    RgTexture shadow{}, hdr{}, color{};
    std::optional<GpuCullOutputs> visible{};
    std::optional<GpuCullOutputs> shadowVisible{};
    bool gpuCulled = false;
};

// Composition root for scene + display + overlay passes.
// Format-independent scene passes and shared Bindless samplers are prepared ONCE across all output
// formats; only DisplayPass and OverlayPass PSOs are cached per output format.
class RenderPipeline {
public:
    RenderPipeline() = default;
    ~RenderPipeline() = default;
    RenderPipeline(const RenderPipeline&) = delete;
    RenderPipeline& operator=(const RenderPipeline&) = delete;

    // Idempotent cold preparation for `outputFormat`. Prepares the format-independent scene core
    // and shared samplers once, then prepares only Display/Overlay for `outputFormat`.
    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& context, rhi::Format outputFormat);

    [[nodiscard]] bool isOutputPrepared(rhi::Format format) const noexcept;
    [[nodiscard]] bool supportsIndirect() const noexcept {
        return m_indirect;
    }
    [[nodiscard]] std::uint32_t maxDrawIndirectCount() const noexcept {
        return m_maxIndirect;
    }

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
    struct SharedSamplers {
        rhi::BindlessHandle pointRepeat{};
        rhi::BindlessHandle linearClamp{};
        rhi::BindlessHandle linearMipClamp{};
        rhi::BindlessHandle shadowComparison{};
        std::uint32_t pointRepeatSlot = 0u;
        std::uint32_t linearClampSlot = 0u;
        std::uint32_t linearMipClampSlot = 0u;
        std::uint32_t shadowComparisonSlot = 0u;
        bool valid = false;

        void release(rhi::BindingSystem& binding) noexcept;
    };

    struct FormatOutputs {
        DisplayPass display;
        OverlayPass overlay;
        bool prepared = false;
    };

    [[nodiscard]] std::expected<void, core::Error> prepareCore(PassPrepareContext& context);

    SharedSamplers m_samplers{};
    GpuCullPass m_cull;
    ShadowPass m_shadow;
    GBufferPass m_gbuffer;
    DeferredLightingPass m_lighting;
    SkyboxPass m_skybox;
    std::array<std::unique_ptr<FormatOutputs>, rhi::kFormatCount> m_outputs{};
    bool m_coreReady = false;
    bool m_indirect = false;
    std::uint32_t m_maxIndirect = 0u;
};

} // namespace ar::render
