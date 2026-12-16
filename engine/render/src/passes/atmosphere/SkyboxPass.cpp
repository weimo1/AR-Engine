#include "passes/atmosphere/SkyboxPass.h"
#include "passes/common/FullscreenPipeline.h"
#include <cmath>
#include "FrameGpu.h"
#include "params/AtmosphereParams.h"
namespace ar::render {
std::expected<void, core::Error>
SkyboxPass::prepare(PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot) {
    if (!sharedSamplerSlot.has_value() && context.sharedSamplers() != nullptr &&
        context.sharedSamplers()->valid()) {
        sharedSamplerSlot = context.sharedSamplers()->linearMipClamp;
    }
    if (sharedSamplerSlot.has_value() && *sharedSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SkyboxPass shared sampler slot must be non-zero"});
    }
    const rhi::BlendState premultipliedAlpha{
        true,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add};
    auto pipeline = prepareFullscreenPipeline(
        context,
        FullscreenPipelineDesc{
            "render_skybox.frag", rhi::Format::Rgba16Float, premultipliedAlpha, "Skybox"});
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    if (sharedSamplerSlot.has_value()) {
        if (m_sampler.valid()) {
            context.binding().unregister(m_sampler);
            m_sampler = {};
        }
        m_samplerSlot = *sharedSamplerSlot;
    } else if (!m_sampler.valid()) {
        auto binding = context.binding().registerSampler(
            context.samplers().preset(rhi::SamplerPreset::LinearMipClamp));
        if (!binding) {
            return std::unexpected(binding.error());
        }
        m_sampler = binding->handle;
        m_samplerSlot = binding->shaderIndex;
    }
    m_pipeline = *pipeline;
    return {};
}
void SkyboxPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_sampler.valid()) {
        binding.unregister(m_sampler);
    }
    m_sampler = {};
    m_samplerSlot = 0;
    m_pipeline = {};
}
std::expected<RgTexture, core::Error>
SkyboxPass::addToGraph(RenderGraph& graph, const SkyboxInputs& inputs) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "SkyboxPass requires successful prepare"});
    }
    auto hdr = graph.textureDesc(inputs.hdr), depth = graph.textureDesc(inputs.depth),
         environment = graph.textureDesc(inputs.environment);
    auto frame = graph.bufferSize(inputs.frame);
    if (!hdr || !depth || !environment || !frame || *frame < sizeof(gpu::FrameGpu) ||
        hdr->type != rhi::ImageType::Image2D || depth->type != rhi::ImageType::Image2D ||
        hdr->format != rhi::Format::Rgba16Float || depth->format != rhi::Format::D32Sfloat ||
        hdr->width == 0 || hdr->height == 0 || hdr->width != depth->width ||
        hdr->height != depth->height || hdr->arrayLayers != 1 || depth->arrayLayers != 1 ||
        hdr->mipLevels != 1 || depth->mipLevels != 1 || hdr->samples != rhi::SampleCount::Count1 ||
        depth->samples != rhi::SampleCount::Count1 ||
        environment->type != rhi::ImageType::ImageCube || environment->arrayLayers != 6 ||
        environment->samples != rhi::SampleCount::Count1 ||
        rhi::isDepthFormat(environment->format) || !std::isfinite(inputs.intensity) ||
        inputs.intensity < 0 || !std::isfinite(inputs.rotationRadians)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SkyboxPass invalid HDR/depth/cube/frame or sampling parameters"});
    }
    struct Data {
        RgSampledTexture depth, environment;
        RgBufferRead frame;
    };
    RgTexture output{};
    const auto pipeline = m_pipeline;
    const auto sampler = m_samplerSlot;
    graph.addRasterPass<Data>(
        "Skybox",
        [&](RasterPassBuilder& b, Data& d) {
            d.depth = b.readTexture(inputs.depth, rhi::ImageAspect::Depth);
            d.environment = b.readTexture(inputs.environment);
            d.frame = b.readBuffer(inputs.frame, rhi::ShaderStage::Fragment);
            output = b.writeColor(0, inputs.hdr, rhi::LoadOp::Load, rhi::StoreOp::Store);
        },
        [pipeline, sampler, intensity = inputs.intensity, rotation = inputs.rotationRadians](
            RasterContext& context, const Data& d) {
            gpu::RenderSkyboxPushParams push{};
            push.depthSlot = context.sampledSlot(d.depth);
            push.environmentSlot = context.sampledSlot(d.environment);
            push.frameSlot = context.bufferSlot(d.frame);
            push.samplerSlot = sampler;
            push.intensity = intensity;
            push.rotationRadians = rotation;
            context.bindPipeline(pipeline);
            context.pushConstants(push);
            context.draw(3);
        });
    return output;
}

std::expected<RgTexture, core::Error> SkyboxPass::addToGraph(
    RenderGraph& graph,
    FrameBlackboard& bb,
    RgTexture environment,
    float intensity,
    float rotationRadians) const {
    auto sky = addToGraph(
        graph,
        SkyboxInputs{
            bb.post.hdrSceneColor,
            bb.gbuffer.depth,
            environment,
            bb.frameCameraUbo,
            intensity,
            rotationRadians});
    if (sky) {
        bb.post.hdrSceneColor = *sky;
    }
    return sky;
}
} // namespace ar::render
