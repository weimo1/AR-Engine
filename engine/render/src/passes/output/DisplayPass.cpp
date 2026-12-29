#include "passes/output/DisplayPass.h"

#include "render/frame/DebugViewResolver.h"

#include <utility>

namespace ar::render {

Texture DisplayPass::render(
    RenderContext& ctx,
    const ViewDesc& view,
    const DisplayPassInputs& inputs,
    TextureTarget& outputTarget) const {
    using DispPush = gpu::RenderDisplayPushParams;
    DebugViewCapabilities caps{};
    caps.shadowsEnabled = true;
    caps.lightCastsShadows = true;
    caps.hzbSupported = true;
    caps.gtaoTemporalSupported = true;
    caps.sharpenSupported = true;
    caps.motionValid = inputs.motion.valid();
    caps.taaDebugVisValid = inputs.taaDebugVis.valid();
    caps.sharpenDebugVisValid = inputs.sharpenDebugVis.valid();
    caps.gtaoEncodedDebugVisValid = inputs.gtaoDebugVis.valid();
    caps.hzbDebugVisValid = inputs.hzbDebugVis.valid();
    caps.sdsmDebugVisValid = inputs.sdsmDebugVis.valid();
    caps.shadowDepthValid =
        true; // Preserve ShadowDepth shader path even if optional shadowDepth is empty.

    const ResolvedDebugView resolved = resolveDebugView(view.config, caps);
    const DebugViewMode mode = view.config.debugView;
    const float bloomIntensity = (resolved.allowsBloom && inputs.bloom.valid())
                                     ? view.config.postProcess.bloom.intensity
                                     : 0.0F;

    auto draw = ctx.fullscreen(m_display);
    DispPush params{};
    params.sourceImageSlot = rhi::kBindlessDefaultSlot;
    params.depthImageSlot = rhi::kBindlessDefaultSlot;
    params.viewMode = resolved.displayShaderViewMode;
    params.encodeSrgb = !view.output.isSrgbFormat ? 1u : 0u;
    params.exposureEV = view.config.exposureEV;
    params.cameraNear = view.camera.nearPlane;
    params.cameraFar = view.camera.farPlane;
    params.bloomImageSlot = 0u;
    params.toneMapMode = static_cast<std::uint32_t>(view.config.postProcess.toneMapping.mode);
    params.bloomIntensity = bloomIntensity;

    draw.bindSampler(&DispPush::samplerSlot, m_sampler.slot());

    const auto bindOptionalColor = [&](std::string_view field,
                                       RgTexture h,
                                       std::uint32_t DispPush::* member,
                                       bool singleMip0 = false) {
        if (!h.valid()) {
            return;
        }
        const Texture tex = ctx.texture(h);
        draw.bindTexture(
            member, singleMip0 ? TextureMip{tex, 0u, true} : TextureMip{tex}, std::nullopt, field);
    };
    const auto bindOptionalDepth =
        [&](std::string_view field, RgTexture h, std::uint32_t DispPush::* member) {
            if (!h.valid()) {
                return;
            }
            draw.bindDepth(member, ctx.texture(h), std::nullopt, field);
        };

    // Declare ONLY the inputs needed by the active debug view so dead-pass culling prunes unused
    // passes.
    if (resolved.usesMotionVectors) {
        bindOptionalColor("motion", inputs.motion, &DispPush::sourceImageSlot);
    } else if (resolved.usesTaaDebugVis) {
        bindOptionalColor("taaDebugVis", inputs.taaDebugVis, &DispPush::sourceImageSlot);
    } else if (resolved.usesSharpenDebugVis) {
        bindOptionalColor("sharpenDebugVis", inputs.sharpenDebugVis, &DispPush::sourceImageSlot);
    } else if (resolved.usesGtaoEncodedDebugVis) {
        bindOptionalColor("gtaoDebugVis", inputs.gtaoDebugVis, &DispPush::sourceImageSlot);
    } else if (resolved.usesHzbDebugVis) {
        bindOptionalColor("hzbDebugVis", inputs.hzbDebugVis, &DispPush::sourceImageSlot);
    } else if (resolved.usesSdsmDebugVis) {
        bindOptionalColor("sdsmDebugVis", inputs.sdsmDebugVis, &DispPush::sourceImageSlot);
    } else if (resolved.usesGtaoGrayscaleDebugVis) {
        bindOptionalColor("hdr", inputs.hdr, &DispPush::sourceImageSlot);
        bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
    } else if (resolved.usesGBufferOrShadowView) {
        switch (mode) {
        case DebugViewMode::BaseColor:
            bindOptionalColor("baseColor", inputs.baseColor, &DispPush::sourceImageSlot);
            bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            break;
        case DebugViewMode::ViewNormal:
            bindOptionalColor("normal", inputs.normal, &DispPush::sourceImageSlot);
            bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            break;
        case DebugViewMode::MetallicRoughness:
            bindOptionalColor("material", inputs.material, &DispPush::sourceImageSlot);
            bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            break;
        case DebugViewMode::MainDepth:
            bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            break;
        case DebugViewMode::ShadowDepth:
            if (inputs.shadowDepth.valid()) {
                const Texture tex = ctx.texture(inputs.shadowDepth);
                const std::uint32_t maxLayer =
                    tex.desc().arrayLayers > 0u ? (tex.desc().arrayLayers - 1u) : 0u;
                const std::uint32_t layer = std::min(view.config.shadow.debugLayer, maxLayer);
                draw.bindDepthLayer(
                    &DispPush::sourceImageSlot, tex, layer, std::nullopt, "shadowDepth");
            }
            break;
        case DebugViewMode::Emissive:
        case DebugViewMode::AmbientOcclusion:
            bindOptionalColor("emissiveAo", inputs.emissiveAo, &DispPush::sourceImageSlot);
            bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            break;
        default:
            break;
        }
    } else {
        bindOptionalColor("hdr", inputs.hdr, &DispPush::sourceImageSlot);
        if (bloomIntensity > 0.0F) {
            bindOptionalColor("bloom", inputs.bloom, &DispPush::bloomImageSlot, true);
        }
    }

    draw.pushConstants(params);
    draw.drawTo(outputTarget.clear({}));
    return outputTarget.current();
}

std::expected<void, core::Error> DisplayPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (outputFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "DisplayPass::prepare requires a valid output color format"});
    }

    auto stagedSampler = m_sampler.stage(
        ctx,
        "DisplayPass",
        rhi::SamplerPreset::LinearClamp,
        &SharedSamplerSlots::linearClamp,
        sharedLinearSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    FullscreenProgram<gpu::RenderDisplayPushParams> candidate = m_display;
    if (!m_display.valid() || m_preparedFormat != outputFormat) {
        auto ok =
            prepareFullscreenStages(ctx, {candidate.stage("render_display.frag", outputFormat)});
        if (!ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }

    stagedSampler->commit();
    m_display = candidate;
    m_preparedFormat = outputFormat;
    return {};
}

std::expected<RgTexture, core::Error> DisplayPass::addToGraph(
    RenderGraph& graph,
    const ViewDesc& view,
    const DisplayPassInputs& inputs,
    RgTexture outputTarget) const {
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "DisplayPass requires successful prepare"});
    }
    auto out = buildEffect<Texture>(graph, "DisplayPass", {}, [&](RenderContext& ctx) {
        auto target = ctx.borrowTarget(outputTarget);
        return render(ctx, view, inputs, target);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

std::expected<RgTexture, core::Error> DisplayPass::addToGraph(
    RenderGraph& graph, const ViewDesc& view, FrameBlackboard& bb, RgTexture outputTarget) const {
    const DisplayPassInputs inputs{
        bb.post.hdrSceneColor,
        bb.post.bloom,
        bb.gbuffer.baseColor,
        bb.gbuffer.normal,
        bb.gbuffer.material,
        bb.gbuffer.depth,
        bb.shadow.directionalDepth,
        bb.gbuffer.emissiveAo,
        bb.gbuffer.motion,
        bb.post.taaDebugVis,
        bb.post.sharpenDebugVis,
        bb.post.gtaoDebugVis,
        bb.visibility.hzbDebugVis,
        bb.shadow.sdsmDebugVis};
    auto outTex = addToGraph(graph, view, inputs, outputTarget);
    if (!outTex) {
        return std::unexpected(std::move(outTex.error()));
    }
    bb.post.ldrTonemapped = *outTex;
    return *outTex;
}

void DisplayPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_display.reset();
    m_preparedFormat = rhi::Format::Undefined;
}

} // namespace ar::render
