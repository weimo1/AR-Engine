#include "render/RenderPasses.h"

#include <utility>

#include "PushConstants.h"
#include "rhi/Sampler.h"

namespace ar::render {

std::expected<void, core::Error> FxaaPass::prepare(
    PassPrepareContext& ctx,
    rhi::Format outputFormat,
    std::optional<std::uint32_t> sharedLinearSamplerSlot) {
    m_format = outputFormat;
    if (sharedLinearSamplerSlot.has_value()) {
        if (*sharedLinearSamplerSlot == 0u) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "FxaaPass shared sampler slot must be non-zero"});
        }
        if (m_ownedSampler.valid()) {
            ctx.binding().unregister(m_ownedSampler);
            m_ownedSampler = {};
        }
        m_samplerSlotOverride = *sharedLinearSamplerSlot;
    } else if (
        (ctx.sharedSamplers() == nullptr || !ctx.sharedSamplers()->valid()) &&
        !m_ownedSampler.valid()) {
        auto reg =
            ctx.binding().registerSampler(ctx.samplers().preset(rhi::SamplerPreset::LinearClamp));
        if (!reg) {
            return std::unexpected(std::move(reg.error()));
        }
        m_ownedSampler = reg->handle;
        m_samplerSlotOverride = reg->shaderIndex;
    }
    return FullscreenEffectPass::prepare(ctx, outputFormat);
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
