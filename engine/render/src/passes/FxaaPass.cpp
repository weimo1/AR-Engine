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

void FxaaPass::setup(FullscreenPassSetup& s, FrameBlackboard& bb) {
    m_ldrSource = s.read(bb.post.ldrTonemapped);
    s.writeColor(m_outputTarget);
}

void FxaaPass::execute(FullscreenPassExec& ctx) {
    const rhi::Extent2D ext = ctx.extent();
    gpu::RenderFxaaPushParams push{};
    push.sourceSlot = ctx.id(m_ldrSource);
    push.samplerSlot = m_samplerSlotOverride != 0u ? m_samplerSlotOverride : ctx.linearSampler();
    push.outputWidth = ext.width;
    push.outputHeight = ext.height;
    push.contrastThreshold = 0.0312F;
    push.relativeThreshold = 0.125F;
    push.subpixelQuality = 0.75F;
    ctx.drawFullscreen(push);
}

RgTexture FxaaPass::addToGraph(RenderGraph& graph, FrameBlackboard& bb, RgTexture outputTarget) {
    m_outputTarget = outputTarget;
    FullscreenEffectPass::addToGraph(graph, bb);
    bb.post.ldrTonemapped = m_outputTarget;
    return m_outputTarget;
}

RgTexture FxaaPass::addToGraph(RenderGraph& graph, RgTexture ldrSource, RgTexture outputTarget) {
    FrameBlackboard bb{};
    bb.post.ldrTonemapped = ldrSource;
    return addToGraph(graph, bb, outputTarget);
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
