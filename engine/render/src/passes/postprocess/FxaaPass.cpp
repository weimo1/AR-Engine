#include "passes/postprocess/FxaaPass.h"

#include <utility>

namespace ar::render {

Texture FxaaPass::render(
    RenderContext& ctx,
    Texture ldrSource,
    TextureTarget& outputTarget,
    FxaaSettings settings,
    std::uint32_t samplerSlotOverride) const {
    using FxaaPush = gpu::RenderFxaaPushParams;
    auto draw = ctx.fullscreen(m_fxaa);
    FxaaPush params{};
    params.contrastThreshold = settings.contrastThreshold;
    params.relativeThreshold = settings.relativeThreshold;
    params.subpixelQuality = settings.subpixelQuality;
    const rhi::Format srcFmt = ldrSource.format();
    params.inputIsLinear =
        (srcFmt == rhi::Format::Rgba8Srgb || srcFmt == rhi::Format::Bgra8Srgb) ? 1u : 0u;

    draw.bindTexture(&FxaaPush::sourceSlot, ldrSource, std::nullopt, "ldrSource");
    draw.bindSampler(
        &FxaaPush::samplerSlot, samplerSlotOverride != 0u ? samplerSlotOverride : m_sampler.slot());
    draw.pushConstants(params);
    draw.drawTo(outputTarget.overwrite());
    return outputTarget.current();
}

std::expected<void, core::Error> FxaaPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    if (outputFormat == rhi::Format::Undefined) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "FxaaPass::prepare requires a valid output color format"});
    }

    auto stagedSampler = m_sampler.stage(
        ctx,
        "FxaaPass",
        rhi::SamplerPreset::LinearClamp,
        &SharedSamplerSlots::linearClamp,
        sharedLinearSamplerSlot);
    if (!stagedSampler) {
        return std::unexpected(std::move(stagedSampler.error()));
    }

    FullscreenProgram<gpu::RenderFxaaPushParams> candidate = m_fxaa;
    if (!m_fxaa.valid() || m_format != outputFormat) {
        auto ok = prepareFullscreenStages(ctx, {candidate.stage("render_fxaa.frag", outputFormat)});
        if (!ok) {
            return std::unexpected(std::move(ok.error()));
        }
    }

    stagedSampler->commit();
    m_fxaa = candidate;
    m_format = outputFormat;
    return {};
}

std::expected<RgTexture, core::Error> FxaaPass::addToGraph(
    RenderGraph& graph,
    RgTexture ldrSource,
    RgTexture outputTarget,
    FxaaSettings settings,
    const SharedSamplerSlots& frameSamplers) const {
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "FxaaPass requires prepare before addToGraph"});
    }
    if (auto epochOk = m_sampler.validateEpoch("FxaaPass", frameSamplers); !epochOk) {
        return std::unexpected(std::move(epochOk.error()));
    }
    const std::uint32_t resolvedSampler =
        m_sampler.resolve(frameSamplers, &SharedSamplerSlots::linearClamp);
    if (resolvedSampler == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "FxaaPass requires a valid linear sampler slot"});
    }
    // Preserve RenderGraph setup-error recording for unreset graphs and invalid handles.
    if (!graph.identity().valid() || !ldrSource.valid() || !outputTarget.valid()) {
        struct InvalidPass {};
        auto probe = addCheckedRasterPass<InvalidPass>(
            graph,
            "FxaaPass",
            [&](RasterPassBuilder& b, InvalidPass&) {
                static_cast<void>(b.readTexture(ldrSource));
                static_cast<void>(
                    b.writeColor(0u, outputTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store));
            },
            [](RasterContext&, const InvalidPass&) {});
        if (!probe) {
            return std::unexpected(std::move(probe.error()));
        }
    }
    auto out = buildEffect<Texture>(graph, "FxaaPass", frameSamplers, [&](RenderContext& ctx) {
        auto target = ctx.borrowTarget(outputTarget);
        return render(ctx, ctx.texture(ldrSource), target, settings, resolvedSampler);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

void FxaaPass::release(rhi::BindingSystem& binding) noexcept {
    m_sampler.release(binding);
    m_format = rhi::Format::Undefined;
    m_fxaa.reset();
}

} // namespace ar::render
