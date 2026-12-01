#include "render/ScenePasses.h"
#include <cmath>
#include "FrameGpu.h"
#include "PushConstants.h"
namespace ar::render {
std::expected<void, core::Error>
SkyboxPass::prepare(PassPrepareContext& context, std::optional<std::uint32_t> sharedSamplerSlot) {
    if (sharedSamplerSlot.has_value() && *sharedSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "SkyboxPass shared sampler slot must be non-zero"});
    }
    auto vert = context.shaders().getOrLoad("fullscreen.vert");
    if (!vert) {
        return std::unexpected(vert.error());
    }
    auto frag = context.shaders().getOrLoad("render_skybox.frag");
    if (!frag) {
        return std::unexpected(frag.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vert;
    desc.fragmentShader = *frag;
    desc.colorFormatCount = 1;
    desc.colorFormats[0] = rhi::Format::Rgba16Float;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.colorBlends[0] = {
        true,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add,
        rhi::BlendFactor::One,
        rhi::BlendFactor::OneMinusSrcAlpha,
        rhi::BlendOp::Add};
    desc.debugName = "Skybox";
    auto pipeline = context.pipelines().getOrCreateGraphicsPipeline(desc);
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
} // namespace ar::render
