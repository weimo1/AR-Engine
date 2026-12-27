#include "passes/output/DisplayPass.h"

#include <utility>

namespace ar::render {

Texture DisplayPass::render(
    RenderContext& ctx,
    const ViewDesc& view,
    const DisplayPassInputs& inputs,
    TextureTarget& outputTarget) const {
    using DispPush = gpu::RenderDisplayPushParams;
    const DebugViewMode mode = view.config.debugView;
    const TemporalDebugView temporalDebug = (mode == DebugViewMode::Final)
                                                ? view.config.postProcess.temporal.debugView
                                                : TemporalDebugView::None;
    const bool motionDebugVis = (temporalDebug != TemporalDebugView::None);
    const TaaDebugView taaDebug = (mode == DebugViewMode::Final && !motionDebugVis &&
                                   view.config.postProcess.usesTaa() && inputs.taaDebugVis.valid())
                                      ? view.config.postProcess.taa.debugView
                                      : TaaDebugView::None;
    const bool taaDebugVis = (taaDebug != TaaDebugView::None);
    const bool taaDebugIsHdr =
        taaDebugVis &&
        (taaDebug == TaaDebugView::CurrentReconstructed ||
         taaDebug == TaaDebugView::ReprojectedHistory || taaDebug == TaaDebugView::ResolvedColor ||
         taaDebug == TaaDebugView::HistoryDifference || taaDebug == TaaDebugView::PreClipHistory ||
         taaDebug == TaaDebugView::PostClipHistory);
    const bool sharpenDebugVis =
        !motionDebugVis && !taaDebugVis && mode == DebugViewMode::Final &&
        view.config.postProcess.sharpen.active() &&
        view.config.postProcess.sharpen.debugView != SharpenDebugView::None &&
        inputs.sharpenDebugVis.valid();
    const GtaoDebugView gtaoDebug =
        (!motionDebugVis && !taaDebugVis && !sharpenDebugVis && mode == DebugViewMode::Final &&
         view.config.postProcess.gtao.active())
            ? view.config.postProcess.gtao.resolvedDebugView()
            : GtaoDebugView::None;
    const bool gtaoEncodedDebugVis =
        (gtaoDebug == GtaoDebugView::TemporalAo || gtaoDebug == GtaoDebugView::HistoryWeight ||
         gtaoDebug == GtaoDebugView::RejectReason) &&
        inputs.gtaoDebugVis.valid();
    const bool gtaoGrayscaleDebugVis =
        !gtaoEncodedDebugVis &&
        (gtaoDebug == GtaoDebugView::RawAo || gtaoDebug == GtaoDebugView::SpatialAo ||
         gtaoDebug == GtaoDebugView::TemporalAo);
    const std::uint32_t shaderViewMode =
        motionDebugVis
            ? (7u + static_cast<std::uint32_t>(temporalDebug))
            : (taaDebugVis ? (taaDebugIsHdr ? 0u : 11u)
                           : ((sharpenDebugVis || gtaoEncodedDebugVis)
                                  ? 11u
                                  : static_cast<std::uint32_t>(
                                        gtaoGrayscaleDebugVis ? DebugViewMode::BaseColor : mode)));
    const float bloomIntensity =
        (!motionDebugVis && !taaDebugVis && !sharpenDebugVis && !gtaoEncodedDebugVis &&
         !gtaoGrayscaleDebugVis && mode == DebugViewMode::Final &&
         view.config.postProcess.bloom.enabled && inputs.bloom.valid())
            ? view.config.postProcess.bloom.intensity
            : 0.0F;

    auto draw = ctx.fullscreen(m_display);
    DispPush params{};
    params.sourceImageSlot = rhi::kBindlessDefaultSlot;
    params.depthImageSlot = rhi::kBindlessDefaultSlot;
    params.viewMode = shaderViewMode;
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
    if (motionDebugVis) {
        bindOptionalColor("motion", inputs.motion, &DispPush::sourceImageSlot);
    } else if (taaDebugVis) {
        bindOptionalColor("taaDebugVis", inputs.taaDebugVis, &DispPush::sourceImageSlot);
    } else if (sharpenDebugVis) {
        bindOptionalColor("sharpenDebugVis", inputs.sharpenDebugVis, &DispPush::sourceImageSlot);
    } else if (gtaoEncodedDebugVis) {
        bindOptionalColor("gtaoDebugVis", inputs.gtaoDebugVis, &DispPush::sourceImageSlot);
    } else {
        switch (mode) {
        case DebugViewMode::Final:
            bindOptionalColor("hdr", inputs.hdr, &DispPush::sourceImageSlot);
            if (gtaoGrayscaleDebugVis) {
                bindOptionalDepth("depth", inputs.depth, &DispPush::depthImageSlot);
            }
            if (bloomIntensity > 0.0F) {
                bindOptionalColor("bloom", inputs.bloom, &DispPush::bloomImageSlot, true);
            }
            break;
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
        bb.post.gtaoDebugVis};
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
