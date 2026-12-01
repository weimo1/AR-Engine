#include "render/RenderPipeline.h"
#include <algorithm>
namespace ar::render {
std::expected<void, core::Error>
RenderPipeline::prepare(PassPrepareContext& context, rhi::Format outputFormat) {
    // Every child retains its cached objects; release remains valid after partial preparation.
    m_ready = false;
    for (auto result :
         {m_cull.prepare(context),
          m_shadow.prepare(context),
          m_gbuffer.prepare(context),
          m_lighting.prepare(context),
          m_skybox.prepare(context),
          m_display.prepare(context, outputFormat),
          m_overlay.prepare(context, outputFormat)}) {
        if (!result) {
            return std::unexpected(result.error());
        }
    }
    m_indirect = context.caps().supportsMultiDrawIndirect &&
                 context.caps().supportsMultiDrawIndirectCount &&
                 context.caps().supportsDrawIndirectFirstInstance;
    m_maxIndirect = context.caps().maxDrawIndirectCount;
    m_outputFormat = outputFormat;
    m_ready = true;
    return {};
}
void RenderPipeline::release(rhi::BindingSystem& binding) noexcept {
    m_overlay.release(binding);
    m_display.release(binding);
    m_skybox.release(binding);
    m_lighting.release(binding);
    m_gbuffer.release(binding);
    m_ready = false;
}
std::expected<RenderPipelineOutputs, core::Error> RenderPipeline::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const RenderPipelineInputs& inputs,
    RgTexture output) {
    const auto invalid = [](const char* message) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
    };
    if (!m_ready) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "RenderPipeline requires prepare"});
    }
    auto target = graph.textureDesc(output);
    if (!target || target->format != m_outputFormat || view.output.format != m_outputFormat ||
        view.renderExtent.width == 0 || view.renderExtent.height == 0) {
        return invalid("RenderPipeline output or render extent mismatch");
    }
    if (view.config.enableShadows && !inputs.shadowCasters) {
        return invalid("RenderPipeline requires separate shadow casters");
    }
    if (view.config.enableIbl && !inputs.environment) {
        return invalid("RenderPipeline requires IBL inputs");
    }
    if (view.config.enableSkybox && !inputs.skybox) {
        return invalid("RenderPipeline requires skybox input");
    }
    if (view.config.enableOverlay && !inputs.overlay) {
        return invalid("RenderPipeline requires overlay input");
    }
    RenderPipelineOutputs result{};
    auto geometry = inputs.geometry;
    if (view.config.enableGpuCull && m_indirect) {
        geometry.capacity = std::min({geometry.capacity, geometry.instanceCount, m_maxIndirect});
        geometry.indirect = m_cull.addToGraph(
            graph, {geometry.instances, geometry.frame, geometry.instanceCount, geometry.capacity});
        result.visible = geometry.indirect;
        result.gpuCulled = true;
    }
    if (view.config.enableShadows) {
        auto casters = *inputs.shadowCasters;
        if (view.config.enableGpuCull && m_indirect) {
            casters.capacity = std::min({casters.capacity, casters.instanceCount, m_maxIndirect});
            casters.indirect = m_cull.addToGraph(
                graph,
                {casters.instances, inputs.shadowFrame, casters.instanceCount, casters.capacity});
        }
        result.shadowVisible = casters.indirect;
        auto depth = m_shadow.addToGraph(graph, casters, inputs.shadowView);
        if (!depth) {
            return std::unexpected(depth.error());
        }
        result.shadow = *depth;
    }
    auto gbuffer = m_gbuffer.addToGraph(graph, geometry, view.renderExtent);
    if (!gbuffer) {
        return std::unexpected(gbuffer.error());
    }
    result.gbuffer = *gbuffer;
    DeferredLightingInputs lighting{};
    lighting.gbuffer = *gbuffer;
    lighting.frame = geometry.frame;
    lighting.light = inputs.light;
    if (view.config.enableShadows) {
        lighting.shadow = result.shadow;
        lighting.receiverDepthBias = inputs.shadowView.depthBias;
        lighting.pcfRadiusTexels = inputs.shadowView.pcfRadiusTexels;
    }
    if (view.config.enableIbl) {
        lighting.environment = inputs.environment;
    }
    auto hdr = m_lighting.addToGraph(graph, lighting, view.renderExtent);
    if (!hdr) {
        return std::unexpected(hdr.error());
    }
    result.hdr = *hdr;
    if (view.config.enableSkybox) {
        auto sky = m_skybox.addToGraph(
            graph,
            {result.hdr,
             gbuffer->depth,
             *inputs.skybox,
             geometry.frame,
             inputs.environmentIntensity,
             inputs.environmentRotation});
        if (!sky) {
            return std::unexpected(sky.error());
        }
        result.hdr = *sky;
    }
    const DisplayPassInputs display{
        result.hdr,
        gbuffer->baseColor,
        gbuffer->normal,
        gbuffer->material,
        gbuffer->depth,
        result.shadow,
        gbuffer->emissiveAo};
    result.color = m_display.addToGraph(graph, view, display, output);
    if (view.config.enableOverlay) {
        result.color = m_overlay.addToGraph(
            graph, *inputs.overlay, result.color, false, view.output.isSrgbFormat);
    }
    return result;
}
} // namespace ar::render
