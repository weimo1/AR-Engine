#pragma once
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
// Composition only. All imported resources and borrowed direct/overlay data must survive recording.
class RenderPipeline {
public:
    [[nodiscard]] std::expected<void, core::Error>
    prepare(PassPrepareContext& context, rhi::Format outputFormat);
    [[nodiscard]] std::expected<RenderPipelineOutputs, core::Error> addToGraph(
        RenderGraph& graph,
        const ViewDesc& view,
        const RenderPipelineInputs& inputs,
        RgTexture output);
    void release(rhi::BindingSystem& binding) noexcept;

private:
    GpuCullPass m_cull;
    ShadowPass m_shadow;
    GBufferPass m_gbuffer;
    DeferredLightingPass m_lighting;
    SkyboxPass m_skybox;
    DisplayPass m_display;
    OverlayPass m_overlay;
    bool m_ready = false, m_indirect = false;
    std::uint32_t m_maxIndirect = 0;
    rhi::Format m_outputFormat = rhi::Format::Undefined;
};
} // namespace ar::render
