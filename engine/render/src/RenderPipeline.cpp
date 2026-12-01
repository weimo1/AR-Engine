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

void RenderPipeline::SharedSamplers::release(rhi::BindingSystem& binding) noexcept {
    const auto drop = [&](rhi::BindlessHandle& handle) {
        if (handle.valid()) {
            if (binding.resolve(handle).has_value()) {
                binding.unregister(handle);
            }
            handle = {};
        }
    };
    drop(shadowComparison);
    drop(linearMipClamp);
    drop(linearClamp);
    drop(pointRepeat);
    pointRepeatSlot = 0u;
    linearClampSlot = 0u;
    linearMipClampSlot = 0u;
    shadowComparisonSlot = 0u;
    valid = false;
}

std::expected<void, core::Error> RenderPipeline::prepareCore(PassPrepareContext& context) {
    if (m_coreReady) {
        return {};
    }

    if (!m_samplers.valid) {
        rhi::SamplerDesc shadowDesc{};
        const auto filtering = context.formatFeatures(rhi::Format::D32Sfloat) &
                               rhi::FormatFeatures::SampledLinearFilter;
        shadowDesc.magFilter = shadowDesc.minFilter =
            filtering != rhi::FormatFeatures::None ? rhi::Filter::Linear : rhi::Filter::Nearest;
        shadowDesc.mipmapMode = rhi::SamplerMipmapMode::Nearest;
        shadowDesc.addressU = shadowDesc.addressV = shadowDesc.addressW =
            rhi::SamplerAddressMode::ClampToBorder;
        shadowDesc.borderColor = rhi::BorderColor::FloatOpaqueWhite;
        shadowDesc.compareEnable = true;
        shadowDesc.compareOp = rhi::CompareOp::LessOrEqual;
        shadowDesc.maxLod = 0.F;
        auto comparison = context.samplers().getOrCreate(shadowDesc);
        if (!comparison) {
            return std::unexpected(comparison.error());
        }

        const std::array<rhi::SamplerHandle, 4> handles{
            context.samplers().preset(rhi::SamplerPreset::PointRepeat),
            context.samplers().preset(rhi::SamplerPreset::LinearClamp),
            context.samplers().preset(rhi::SamplerPreset::LinearMipClamp),
            *comparison};

        SharedSamplers staged{};
        struct RollbackGuard {
            rhi::BindingSystem& binding;
            SharedSamplers& samplers;
            bool committed = false;
            ~RollbackGuard() {
                if (!committed) {
                    samplers.release(binding);
                }
            }
        } guard{context.binding(), staged};

        for (std::size_t i = 0u; i < handles.size(); ++i) {
            if (!handles[i].valid()) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InitializationFailed,
                        core::ErrorStage::Capability,
                        "RenderPipeline failed to acquire shared sampler handle"});
            }
            auto reg = context.binding().registerSampler(handles[i]);
            if (!reg) {
                return std::unexpected(reg.error());
            }
            if (i == 0u) {
                staged.pointRepeat = reg->handle;
                staged.pointRepeatSlot = reg->shaderIndex;
            } else if (i == 1u) {
                staged.linearClamp = reg->handle;
                staged.linearClampSlot = reg->shaderIndex;
            } else if (i == 2u) {
                staged.linearMipClamp = reg->handle;
                staged.linearMipClampSlot = reg->shaderIndex;
            } else {
                staged.shadowComparison = reg->handle;
                staged.shadowComparisonSlot = reg->shaderIndex;
            }
        }
        staged.valid = true;
        guard.committed = true;
        m_samplers = staged;
    }

    const std::array<std::uint32_t, 2> lightingSamplers{
        m_samplers.linearMipClampSlot, m_samplers.shadowComparisonSlot};
    for (auto result :
         {m_cull.prepare(context),
          m_shadow.prepare(context),
          m_gbuffer.prepare(context, m_samplers.pointRepeatSlot),
          m_lighting.prepare(context, lightingSamplers),
          m_skybox.prepare(context, m_samplers.linearMipClampSlot)}) {
        if (!result) {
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

    auto out = std::make_unique<FormatOutputs>();
    if (auto display = out->display.prepare(context, outputFormat, m_samplers.linearClampSlot);
        !display) {
        out->display.release(context.binding());
        return std::unexpected(display.error());
    }
    if (auto overlay = out->overlay.prepare(context, outputFormat, m_samplers.linearClampSlot);
        !overlay) {
        out->overlay.release(context.binding());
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
            out->display.release(binding);
            out.reset();
        }
    }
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

    const DisplayPassInputs display{
        result.hdr,
        gbuffer->baseColor,
        gbuffer->normal,
        gbuffer->material,
        gbuffer->depth,
        result.shadow,
        gbuffer->emissiveAo};
    result.color = formatOut.display.addToGraph(graph, view, display, output);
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
