#include "render/RenderPipeline.h"

#include <algorithm>
#include <array>

namespace ar::render {

namespace {

std::unexpected<core::Error> invalidArg(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
}

std::unexpected<core::Error> invalidState(const char* message) {
    return std::unexpected(
        core::Error{core::ErrorCategory::InvalidState, core::ErrorStage::Validation, message});
}

} // namespace

std::expected<void, core::Error> RenderPipeline::prepareCore(PassPrepareContext& context) {
    if (m_coreReady) {
        return {};
    }

    if (auto ok = m_samplers.prepare(context); !ok) {
        return std::unexpected(ok.error());
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_samplers.slots());
    for (auto result :
         {m_cull.prepare(sharedCtx),
          m_shadow.prepare(sharedCtx),
          m_gbuffer.prepare(sharedCtx),
          m_lighting.prepare(sharedCtx),
          m_skybox.prepare(sharedCtx),
          m_bloom.prepare(sharedCtx)}) {
        if (!result) {
            m_bloom.release(context.binding());
            m_skybox.release(context.binding());
            m_lighting.release(context.binding());
            m_gbuffer.release(context.binding());
            m_samplers.release(context.binding());
            return std::unexpected(result.error());
        }
    }

    m_indirect = context.caps().supportsMultiDrawIndirect &&
                 context.caps().supportsMultiDrawIndirectCount &&
                 context.caps().supportsDrawIndirectFirstInstance;
    m_maxIndirect = context.caps().maxDrawIndirectCount;
    m_coreReady = true;
    return {};
}

std::expected<void, core::Error>
RenderPipeline::prepare(PassPrepareContext& context, rhi::Format outputFormat) {
    const auto index = static_cast<std::size_t>(outputFormat);
    if (outputFormat == rhi::Format::Undefined || index >= m_outputs.size()) {
        return invalidArg("RenderPipeline invalid output format");
    }
    if (auto coreReady = prepareCore(context); !coreReady) {
        return std::unexpected(coreReady.error());
    }
    if (m_outputs[index] && m_outputs[index]->prepared) {
        return {};
    }

    PassPrepareContext sharedCtx = context.withSharedSamplers(m_samplers.slots());
    auto out = std::make_unique<FormatOutputs>();
    if (auto display = out->display.prepare(sharedCtx, outputFormat); !display) {
        out->display.release(context.binding());
        return std::unexpected(display.error());
    }
    if (auto fxaa = out->fxaa.prepare(sharedCtx, outputFormat); !fxaa) {
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(fxaa.error());
    }
    if (auto overlay = out->overlay.prepare(sharedCtx, outputFormat); !overlay) {
        out->overlay.release(context.binding());
        out->fxaa.release(context.binding());
        out->display.release(context.binding());
        return std::unexpected(overlay.error());
    }
    out->prepared = true;
    m_outputs[index] = std::move(out);
    return {};
}

bool RenderPipeline::isOutputPrepared(rhi::Format format) const noexcept {
    const auto index = static_cast<std::size_t>(format);
    return m_coreReady && format != rhi::Format::Undefined && index < m_outputs.size() &&
           m_outputs[index] && m_outputs[index]->prepared;
}

void RenderPipeline::release(rhi::BindingSystem& binding) noexcept {
    for (auto& out : m_outputs) {
        if (out) {
            out->overlay.release(binding);
            out->fxaa.release(binding);
            out->display.release(binding);
            out.reset();
        }
    }
    m_bloom.release(binding);
    m_skybox.release(binding);
    m_lighting.release(binding);
    m_gbuffer.release(binding);
    m_samplers.release(binding);
    m_coreReady = false;
    m_indirect = false;
    m_maxIndirect = 0u;
}

std::expected<RenderPipelineOutputs, core::Error> RenderPipeline::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const RenderPipelineInputs& inputs,
    RgTexture output) {
    if (!isOutputPrepared(view.output.format)) {
        return invalidState("RenderPipeline requires prepare for output format");
    }
    auto target = graph.textureDesc(output);
    if (!target || target->format != view.output.format || view.renderExtent.width == 0u ||
        view.renderExtent.height == 0u) {
        return invalidArg("RenderPipeline output or render extent mismatch");
    }
    if (view.config.enableShadows && !inputs.shadowCasters) {
        return invalidArg("RenderPipeline requires separate shadow casters");
    }
    if (view.config.enableIbl && !inputs.environment) {
        return invalidArg("RenderPipeline requires IBL inputs");
    }
    if (view.config.enableSkybox && !inputs.skybox) {
        return invalidArg("RenderPipeline requires skybox input");
    }
    if (view.config.enableOverlay && !inputs.overlay) {
        return invalidArg("RenderPipeline requires overlay input");
    }

    auto& formatOut = *m_outputs[static_cast<std::size_t>(view.output.format)];
    RenderPipelineOutputs result{};
    auto geometry = inputs.geometry;
    if (view.config.enableGpuCull && m_indirect) {
        const std::uint32_t requested = (std::min)(geometry.capacity, geometry.instanceCount);
        if (requested > m_maxIndirect) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Capability,
                    "RenderPipeline GPU-cull capacity exceeds device maxDrawIndirectCount"});
        }
        geometry.capacity = requested;
        geometry.indirectDrawCount.reset();
        geometry.indirect = m_cull.addToGraph(
            graph, {geometry.instances, geometry.frame, geometry.instanceCount, geometry.capacity});
        result.visible = geometry.indirect;
        result.gpuCulled = true;
    } else if (geometry.indirect.has_value()) {
        result.visible = geometry.indirect;
        result.gpuCulled = false;
    }

    if (view.config.enableShadows) {
        auto casters = *inputs.shadowCasters;
        if (view.config.enableGpuCull && m_indirect) {
            const std::uint32_t requested = (std::min)(casters.capacity, casters.instanceCount);
            if (requested > m_maxIndirect) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        "RenderPipeline shadow GPU-cull capacity exceeds device "
                        "maxDrawIndirectCount"});
            }
            casters.capacity = requested;
            casters.indirectDrawCount.reset();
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

    RgTexture bloomTex{};
    if (view.config.debugView == DebugViewMode::Final && view.config.postProcess.bloomEnabled &&
        view.config.postProcess.bloomIntensity > 0.0F) {
        auto bloom = m_bloom.addToGraph(graph, result.hdr, view.config.postProcess);
        if (!bloom) {
            return std::unexpected(bloom.error());
        }
        bloomTex = bloom->bloom;
    }

    const DisplayPassInputs display{
        result.hdr,
        bloomTex,
        gbuffer->baseColor,
        gbuffer->normal,
        gbuffer->material,
        gbuffer->depth,
        result.shadow,
        gbuffer->emissiveAo};
    if (view.config.debugView == DebugViewMode::Final && view.config.postProcess.fxaaEnabled) {
        RgTextureDesc ldrDesc{};
        ldrDesc.type = rhi::ImageType::Image2D;
        ldrDesc.format = view.output.format;
        ldrDesc.width = target->width;
        ldrDesc.height = target->height;
        ldrDesc.mipLevels = 1u;
        ldrDesc.arrayLayers = 1u;
        ldrDesc.samples = rhi::SampleCount::Count1;
        const RgTexture displayLdr = graph.createTexture("PostProcess.DisplayLdr", ldrDesc);
        const RgTexture ldrReady = formatOut.display.addToGraph(graph, view, display, displayLdr);
        result.color = formatOut.fxaa.addToGraph(graph, ldrReady, output);
    } else {
        result.color = formatOut.display.addToGraph(graph, view, display, output);
    }
    if (view.config.enableOverlay) {
        result.color = formatOut.overlay.addToGraph(
            graph, *inputs.overlay, result.color, false, view.output.isSrgbFormat);
    }
    return result;
}

std::expected<RgTexture, core::Error> RenderPipeline::addOverlayToGraph(
    RenderGraph& graph,
    const RenderOutputTarget& target,
    const OverlayPassInputs& overlay,
    RgTexture output) const {
    if (!isOutputPrepared(target.format)) {
        return invalidState("RenderPipeline requires prepare for overlay output format");
    }
    const auto desc = graph.textureDesc(output);
    if (!desc || desc->format != target.format || desc->width == 0u || desc->height == 0u) {
        return invalidArg("RenderPipeline overlay output target mismatch");
    }
    const auto& formatOut = *m_outputs[static_cast<std::size_t>(target.format)];
    return formatOut.overlay.addToGraph(
        graph, overlay, output, target.clearBeforeOverlay, target.isSrgbFormat);
}

} // namespace ar::render
