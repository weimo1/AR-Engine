#include "passes/postprocess/ShaderLabPass.h"

#include <utility>

namespace ar::render {

Texture ShaderLabPass::render(
    RenderContext& ctx,
    Texture hdrSource,
    TextureTarget& outputTarget,
    const ShaderLabParams& params,
    std::uint32_t samplerSlot) const {
    using LabPush = gpu::RenderShaderLabPushParams;
    auto draw = ctx.fullscreen(m_lab);
    LabPush push{};
    push.p0 = params.values[0];
    push.p1 = params.values[1];
    push.p2 = params.values[2];
    push.p3 = params.values[3];
    push.p4 = params.values[4];
    push.p5 = params.values[5];
    push.p6 = params.values[6];
    push.p7 = params.values[7];

    draw.bindTexture(&LabPush::sourceSlot, hdrSource, std::nullopt, "hdrSource");
    draw.bindSampler(&LabPush::samplerSlot, samplerSlot);
    draw.pushConstants(push);
    draw.drawTo(outputTarget.overwrite());
    return outputTarget.current();
}

std::expected<void, core::Error> ShaderLabPass::prepare(PassPrepareContext& ctx) {
    const SharedSamplerSlots candidateSamplers =
        (ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid()) ? *ctx.sharedSamplers()
                                                                           : SharedSamplerSlots{};
    if (!m_lab.valid()) {
        FullscreenProgram<gpu::RenderShaderLabPushParams> next{};
        auto ok = prepareFullscreenStages(
            ctx, {next.stage("render_shader_lab.frag", rhi::Format::Rgba16Float)});
        if (!ok) {
            return ok;
        }
        m_lab = next;
    }
    m_samplers = candidateSamplers;
    return {};
}

std::expected<RgTexture, core::Error> ShaderLabPass::addToGraph(
    RenderGraph& graph,
    RgTexture hdrSource,
    RgTexture outputTarget,
    const ShaderLabParams& params,
    const SharedSamplerSlots& frameSamplers) const {
    if (!m_lab.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass requires prepare before addToGraph"});
    }
    if (m_samplers.bindingEpoch != 0u && frameSamplers.bindingEpoch != m_samplers.bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass rejected stale or zero SharedSamplerSlots bindingEpoch"});
    }
    const std::uint32_t resolvedSampler =
        frameSamplers.valid() ? frameSamplers.linearClamp : m_samplers.linearClamp;
    if (resolvedSampler == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass requires a valid shared linear sampler slot"});
    }

    auto out = buildEffect<Texture>(graph, "ShaderLabPass", frameSamplers, [&](RenderContext& ctx) {
        auto target = ctx.borrowTarget(outputTarget);
        return render(ctx, ctx.texture(hdrSource), target, params, resolvedSampler);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

std::expected<RgTexture, core::Error> ShaderLabPass::addToGraph(
    RenderGraph& graph,
    RgTexture hdrSource,
    const ShaderLabParams& params,
    const SharedSamplerSlots& frameSamplers) const {
    if (!params.enabled) {
        return hdrSource;
    }
    if (!m_lab.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass requires prepare before addToGraph"});
    }
    if (m_samplers.bindingEpoch != 0u && frameSamplers.bindingEpoch != m_samplers.bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass rejected stale or zero SharedSamplerSlots bindingEpoch"});
    }
    const std::uint32_t resolvedSampler =
        frameSamplers.valid() ? frameSamplers.linearClamp : m_samplers.linearClamp;
    if (resolvedSampler == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass requires a valid shared linear sampler slot"});
    }
    auto srcDesc =
        requireImage2D(graph, "ShaderLabPass", "hdrSource", hdrSource, rhi::Format::Rgba16Float);
    if (!srcDesc) {
        return std::unexpected(std::move(srcDesc.error()));
    }

    auto out = buildEffect<Texture>(graph, "ShaderLabPass", frameSamplers, [&](RenderContext& ctx) {
        auto labOut = ctx.createTexture(
            {"PostProcess.ShaderLabHdr",
             rhi::Format::Rgba16Float,
             rhi::Extent2D{srcDesc->width, srcDesc->height}});
        return render(ctx, Texture{hdrSource, *srcDesc}, labOut, params, resolvedSampler);
    });
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    return out->rg();
}

} // namespace ar::render
