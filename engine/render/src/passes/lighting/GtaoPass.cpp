#include "passes/lighting/GtaoPass.h"

#include <string>
#include <utility>

#include "FrameGpu.h"
#include "params/LightingParams.h"
#include "passes/common/FullscreenPipeline.h"

namespace ar::render {

std::expected<void, core::Error> GtaoPass::prepare(PassPrepareContext& ctx) {
    FullscreenPipelineDesc mainDesc{};
    mainDesc.fragmentShader = "render_gtao.frag";
    mainDesc.colorFormat = rhi::Format::R8Unorm;
    mainDesc.debugName = "GtaoMain";
    auto mainPso = prepareFullscreenPipeline(ctx, mainDesc);
    if (!mainPso) {
        return std::unexpected(std::move(mainPso.error()));
    }
    FullscreenPipelineDesc blurDesc{};
    blurDesc.fragmentShader = "render_gtao_blur.frag";
    blurDesc.colorFormat = rhi::Format::R8Unorm;
    blurDesc.debugName = "GtaoBlur";
    auto blurPso = prepareFullscreenPipeline(ctx, blurDesc);
    if (!blurPso) {
        return std::unexpected(std::move(blurPso.error()));
    }
    m_mainPipeline = *mainPso;
    m_blurPipeline = *blurPso;
    m_bindingEpoch =
        (ctx.sharedSamplers() != nullptr && ctx.sharedSamplers()->valid())
            ? ctx.sharedSamplers()->bindingEpoch
            : 0u;
    return {};
}

std::expected<RgTexture, core::Error> GtaoPass::addToGraph(
    RenderGraph& graph, FrameBlackboard& bb, const PostProcessSettings& settings) const {
    if (!settings.gtaoEnabled || settings.gtaoStrength <= 0.0F) {
        return RgTexture{};
    }
    if (!isPrepared()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass requires successful prepare before addToGraph"});
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (m_bindingEpoch != 0u && bb.samplers.bindingEpoch != m_bindingEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass rejected stale or zero SharedSamplerSlots bindingEpoch " +
                    std::to_string(bb.samplers.bindingEpoch) + " (expected " +
                    std::to_string(m_bindingEpoch) + ")"});
    }
    if (!isValidPostProcessSettings(settings)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoPass received invalid PostProcessSettings"});
    }

    const auto depthDesc = graph.textureDesc(bb.gbuffer.depth);
    const auto normalDesc = graph.textureDesc(bb.gbuffer.normal);
    const auto frameSize = graph.bufferSize(bb.frameCameraUbo);
    const auto validAttachment = [](const auto& desc, rhi::Format format) {
        return desc && desc->type == rhi::ImageType::Image2D && desc->format == format &&
               desc->width != 0u && desc->height != 0u && desc->mipLevels == 1u &&
               desc->arrayLayers == 1u && desc->samples == rhi::SampleCount::Count1;
    };
    if (!frameSize || *frameSize < sizeof(gpu::FrameGpu) ||
        !validAttachment(depthDesc, rhi::Format::D32Sfloat) ||
        !validAttachment(normalDesc, rhi::Format::Rgba16Float) ||
        depthDesc->width != normalDesc->width || depthDesc->height != normalDesc->height) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GtaoPass requires valid matching GBuffer depth, normal, and frameCameraUbo"});
    }

    RgTextureDesc aoDesc{};
    aoDesc.type = rhi::ImageType::Image2D;
    aoDesc.format = rhi::Format::R8Unorm;
    aoDesc.width = depthDesc->width;
    aoDesc.height = depthDesc->height;
    aoDesc.mipLevels = 1u;
    aoDesc.arrayLayers = 1u;
    aoDesc.samples = rhi::SampleCount::Count1;

    const RgTexture rawTarget = graph.createTexture("PostProcess.GtaoRaw", aoDesc);
    const RgTexture filteredTarget = graph.createTexture("PostProcess.GtaoFiltered", aoDesc);

    struct GtaoMainData {
        RgSampledTexture depth{};
        RgSampledTexture normal{};
        RgBufferRead frame{};
        float radiusMeters = 0.75F;
        float strength = 1.0F;
        float falloff = 0.65F;
    };

    RgTexture rawOut{};
    const rhi::PipelineHandle mainPso = m_mainPipeline;
    const std::uint16_t mainPassId = graph.addRasterPass<GtaoMainData>(
        "GtaoMain",
        [&](RasterPassBuilder& b, GtaoMainData& d) {
            b.setDebugColor({0.35F, 0.75F, 0.55F, 1.0F});
            d.depth = b.readTexture(bb.gbuffer.depth, rhi::ImageAspect::Depth);
            d.normal = b.readTexture(bb.gbuffer.normal);
            d.frame = b.readBuffer(bb.frameCameraUbo, rhi::ShaderStage::Fragment);
            d.radiusMeters = settings.gtaoRadiusMeters;
            d.strength = settings.gtaoStrength;
            d.falloff = settings.gtaoFalloff;
            rawOut = b.writeColor(0u, rawTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [mainPso](RasterContext& ctx, const GtaoMainData& d) {
            const auto area = ctx.renderArea();
            gpu::RenderGtaoPushParams push{};
            push.depthSlot = ctx.sampledSlot(d.depth);
            push.normalSlot = ctx.sampledSlot(d.normal);
            push.frameSlot = ctx.bufferSlot(d.frame);
            push.outputWidth = area.extent.width;
            push.outputHeight = area.extent.height;
            push.radiusMeters = d.radiusMeters;
            push.strength = d.strength;
            push.falloff = d.falloff;
            ctx.bindPipeline(mainPso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (mainPassId == kInvalidRgResourceId) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass failed to register GtaoMain raster pass"});
    }

    struct GtaoBlurData {
        RgSampledTexture rawAo{};
        RgSampledTexture depth{};
        RgSampledTexture normal{};
        RgBufferRead frame{};
    };

    RgTexture filteredOut{};
    const rhi::PipelineHandle blurPso = m_blurPipeline;
    const std::uint16_t blurPassId = graph.addRasterPass<GtaoBlurData>(
        "GtaoBlur",
        [&](RasterPassBuilder& b, GtaoBlurData& d) {
            b.setDebugColor({0.45F, 0.85F, 0.65F, 1.0F});
            d.rawAo = b.readTexture(rawOut);
            d.depth = b.readTexture(bb.gbuffer.depth, rhi::ImageAspect::Depth);
            d.normal = b.readTexture(bb.gbuffer.normal);
            d.frame = b.readBuffer(bb.frameCameraUbo, rhi::ShaderStage::Fragment);
            filteredOut =
                b.writeColor(0u, filteredTarget, rhi::LoadOp::DontCare, rhi::StoreOp::Store);
        },
        [blurPso](RasterContext& ctx, const GtaoBlurData& d) {
            const auto area = ctx.renderArea();
            gpu::RenderGtaoBlurPushParams push{};
            push.rawAoSlot = ctx.sampledSlot(d.rawAo);
            push.depthSlot = ctx.sampledSlot(d.depth);
            push.normalSlot = ctx.sampledSlot(d.normal);
            push.frameSlot = ctx.bufferSlot(d.frame);
            push.outputWidth = area.extent.width;
            push.outputHeight = area.extent.height;
            ctx.bindPipeline(blurPso);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (blurPassId == kInvalidRgResourceId) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GtaoPass failed to register GtaoBlur raster pass"});
    }

    bb.post.screenSpaceAo = filteredOut;
    return filteredOut;
}

void GtaoPass::release() noexcept {
    m_mainPipeline = {};
    m_blurPipeline = {};
    m_bindingEpoch = 0u;
}

} // namespace ar::render
