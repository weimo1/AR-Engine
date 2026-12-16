#include "passes/postprocess/FxaaPass.h"

#include <utility>

#include "params/PostProcessParams.h"
#include "rhi/Sampler.h"

namespace ar::render {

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
    if (sharedLinearSamplerSlot.has_value() && *sharedLinearSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "FxaaPass shared sampler slot must be non-zero"});
    }

    // Build candidate sampler state first so mid-prepare failure preserves the prior valid state.
    const bool useExplicit = sharedLinearSamplerSlot.has_value();
    const bool useContextShared =
        !useExplicit && ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid();

    rhi::BindlessHandle newlyRegisteredOwned{};
    std::uint32_t candidateOverride = 0u;
    bool keepExistingOwned = false;

    if (useExplicit) {
        candidateOverride = *sharedLinearSamplerSlot;
    } else if (useContextShared) {
        candidateOverride = 0u;
    } else if (m_ownedSampler.valid()) {
        keepExistingOwned = true;
        candidateOverride = m_samplerSlotOverride;
    } else {
        auto reg =
            ctx.binding().registerSampler(ctx.samplers().preset(rhi::SamplerPreset::LinearClamp));
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        newlyRegisteredOwned = reg->handle;
        candidateOverride = reg->shaderIndex;
    }

    auto basePrepared = FullscreenEffectPass::prepare(ctx, outputFormat);
    if (!basePrepared) {
        if (newlyRegisteredOwned.valid()) {
            ctx.binding().unregister(newlyRegisteredOwned);
        }
        return std::unexpected(std::move(basePrepared.error()));
    }

    // Commit: unregister superseded owned sampler only after base prepare succeeds.
    if (!keepExistingOwned && m_ownedSampler.valid()) {
        if (ctx.binding().resolve(m_ownedSampler).has_value()) {
            ctx.binding().unregister(m_ownedSampler);
        }
        m_ownedSampler = {};
    }
    if (newlyRegisteredOwned.valid()) {
        m_ownedSampler = newlyRegisteredOwned;
    }
    m_samplerSlotOverride = candidateOverride;
    m_format = outputFormat;
    return {};
}

namespace {

struct FxaaPassData {
    TextureInput ldrSource{};
    std::uint32_t samplerSlot = 0u;
    FxaaSettings settings{};
};

void recordFxaa(FullscreenPassExec& ctx, const FxaaPassData& data) {
    const rhi::Extent2D ext = ctx.extent();
    gpu::RenderFxaaPushParams push{};
    push.sourceSlot = ctx.id(data.ldrSource);
    push.samplerSlot = data.samplerSlot != 0u ? data.samplerSlot : ctx.linearSampler();
    push.outputWidth = ext.width;
    push.outputHeight = ext.height;
    push.contrastThreshold = data.settings.contrastThreshold;
    push.relativeThreshold = data.settings.relativeThreshold;
    push.subpixelQuality = data.settings.subpixelQuality;
    ctx.drawFullscreen(push);
}

} // namespace

std::expected<RgTexture, core::Error> FxaaPass::addToGraph(
    RenderGraph& graph,
    RgTexture ldrSource,
    RgTexture outputTarget,
    FxaaSettings settings,
    const SharedSamplerSlots& frameSamplers) const {
    const std::uint32_t resolvedSampler =
        m_samplerSlotOverride != 0u
            ? m_samplerSlotOverride
            : (frameSamplers.valid() ? frameSamplers.linearClamp : preparedSamplers().linearClamp);
    if (resolvedSampler == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "FxaaPass requires a valid linear sampler slot"});
    }

    RgTexture candidateOut = outputTarget;
    auto passId = addPass<FxaaPassData>(
        graph,
        frameSamplers,
        [&](FullscreenPassSetup& s, FxaaPassData& data) {
            data.ldrSource = s.read(ldrSource);
            data.samplerSlot = resolvedSampler;
            data.settings = settings;
            s.writeColor(candidateOut);
        },
        recordFxaa);
    if (!passId) {
        return std::unexpected(std::move(passId.error()));
    }
    if (!candidateOut.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "FxaaPass failed to produce a valid output texture version"});
    }
    return candidateOut;
}

std::expected<RgTexture, core::Error> FxaaPass::addToGraph(
    RenderGraph& graph, FrameBlackboard& bb, RgTexture outputTarget, FxaaSettings settings) const {
    if (preparedSamplers().bindingEpoch != 0u &&
        bb.samplers.bindingEpoch != preparedSamplers().bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "FxaaPass rejected stale or zero SharedSamplerSlots bindingEpoch"});
    }
    auto out = addToGraph(graph, bb.post.ldrTonemapped, outputTarget, settings, bb.samplers);
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    bb.post.ldrTonemapped = *out;
    return *out;
}

void FxaaPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_ownedSampler.valid()) {
        if (binding.resolve(m_ownedSampler).has_value()) {
            binding.unregister(m_ownedSampler);
        }
        m_ownedSampler = {};
    }
    m_samplerSlotOverride = 0u;
    m_format = rhi::Format::Undefined;
    FullscreenEffectPass::release();
}

} // namespace ar::render
