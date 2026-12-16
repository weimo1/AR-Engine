#include "passes/postprocess/ShaderLabPass.h"

#include <utility>

#include "params/PostProcessParams.h"

namespace ar::render {

namespace {

struct ShaderLabPassData {
    TextureInput hdrSource{};
    std::uint32_t samplerSlot = 0u;
    ShaderLabParams params{};
};

void recordShaderLab(FullscreenPassExec& ctx, const ShaderLabPassData& data) {
    const rhi::Extent2D ext = ctx.extent();
    gpu::RenderShaderLabPushParams push{};
    push.sourceSlot = ctx.id(data.hdrSource);
    push.samplerSlot = data.samplerSlot != 0u ? data.samplerSlot : ctx.linearSampler();
    push.outputWidth = ext.width;
    push.outputHeight = ext.height;
    push.p0 = data.params.values[0];
    push.p1 = data.params.values[1];
    push.p2 = data.params.values[2];
    push.p3 = data.params.values[3];
    push.p4 = data.params.values[4];
    push.p5 = data.params.values[5];
    push.p6 = data.params.values[6];
    push.p7 = data.params.values[7];
    ctx.drawFullscreen(push);
}

} // namespace

std::expected<void, core::Error> ShaderLabPass::prepare(PassPrepareContext& ctx) {
    return FullscreenEffectPass::prepare(ctx, rhi::Format::Rgba16Float);
}

std::expected<RgTexture, core::Error> ShaderLabPass::addToGraph(
    RenderGraph& graph,
    RgTexture hdrSource,
    RgTexture outputTarget,
    const ShaderLabParams& params,
    const SharedSamplerSlots& frameSamplers) const {
    const std::uint32_t resolvedSampler =
        frameSamplers.valid() ? frameSamplers.linearClamp : preparedSamplers().linearClamp;
    if (resolvedSampler == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass requires a valid shared linear sampler slot"});
    }

    RgTexture candidateOut = outputTarget;
    auto passId = addPass<ShaderLabPassData>(
        graph,
        frameSamplers,
        [&](FullscreenPassSetup& s, ShaderLabPassData& data) {
            data.hdrSource = s.read(hdrSource);
            data.samplerSlot = resolvedSampler;
            data.params = params;
            s.writeColor(candidateOut);
        },
        recordShaderLab);
    if (!passId) {
        return std::unexpected(std::move(passId.error()));
    }
    if (!candidateOut.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShaderLabPass failed to produce a valid HDR output texture version"});
    }
    return candidateOut;
}

std::expected<RgTexture, core::Error> ShaderLabPass::addToGraph(
    RenderGraph& graph, FrameBlackboard& bb, const ShaderLabParams& params) const {
    if (!params.enabled) {
        return bb.post.hdrSceneColor;
    }
    if (preparedSamplers().bindingEpoch != 0u &&
        bb.samplers.bindingEpoch != preparedSamplers().bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShaderLabPass rejected stale or zero SharedSamplerSlots bindingEpoch"});
    }
    const auto srcDesc = graph.textureDesc(bb.post.hdrSceneColor);
    if (!srcDesc || srcDesc->width == 0u || srcDesc->height == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ShaderLabPass requires a valid HDR source texture in FrameBlackboard"});
    }
    RgTextureDesc outDesc{};
    outDesc.type = rhi::ImageType::Image2D;
    outDesc.format = rhi::Format::Rgba16Float;
    outDesc.width = srcDesc->width;
    outDesc.height = srcDesc->height;
    outDesc.mipLevels = 1u;
    outDesc.arrayLayers = 1u;
    outDesc.samples = rhi::SampleCount::Count1;
    const RgTexture labOut = graph.createTexture("PostProcess.ShaderLabHdr", outDesc);
    auto out = addToGraph(graph, bb.post.hdrSceneColor, labOut, params, bb.samplers);
    if (!out) {
        return std::unexpected(std::move(out.error()));
    }
    bb.post.hdrSceneColor = *out;
    return *out;
}

} // namespace ar::render
