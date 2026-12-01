#include "render/MipChainPass.h"
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include "PushConstants.h"
namespace ar::render {
std::expected<void, core::Error> MipChainPass::prepare(PassPrepareContext& context) {
    auto vertex = context.shaders().getOrLoad("fullscreen.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = context.shaders().getOrLoad("render_mip.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.colorFormatCount = 1;
    desc.colorFormats[0] = rhi::Format::Rgba16Float;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.debugName = "MipChain";
    auto pipeline = context.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    m_pipeline = *pipeline;
    return {};
}
std::expected<MipChainOutputs, core::Error>
MipChainPass::addToGraph(RenderGraph& graph, RgTexture source, MipChainConfig config) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "MipChainPass requires successful prepare"});
    }
    auto desc = graph.textureDesc(source);
    if (!desc || desc->type != rhi::ImageType::Image2D ||
        desc->format != rhi::Format::Rgba16Float || desc->width == 0 || desc->height == 0 ||
        desc->mipLevels != 1 || desc->arrayLayers != 1 ||
        desc->samples != rhi::SampleCount::Count1) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "MipChainPass requires single-mip RGBA16F 2D input"});
    }
    const auto natural =
        static_cast<std::uint32_t>(std::bit_width(std::max(desc->width, desc->height)));
    if (config.levels > natural) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "MipChainPass levels exceed the natural chain"});
    }
    if (!config.enabled) {
        return MipChainOutputs{source, 1};
    }
    const auto count = config.levels == 0 ? natural : config.levels;
    desc->mipLevels = count;
    auto texture = graph.createTexture("PostprocessMipChain", *desc);
    const auto pipeline = m_pipeline;
    for (std::uint32_t mip = 0; mip < count; ++mip) {
        struct Data {
            RgSampledTexture source;
        };
        const auto previous = mip == 0 ? source : texture;
        const auto width = std::max(1u, desc->width >> mip),
                   height = std::max(1u, desc->height >> mip);
        std::array<char, 32> label{'M', 'i', 'p', 'C', 'h', 'a', 'i', 'n', '.'};
        const auto digits = std::to_chars(label.data() + 9, label.data() + label.size(), mip);
        const std::string_view name{
            label.data(), static_cast<std::size_t>(digits.ptr - label.data())};
        graph.addRasterPass<Data>(
            name,
            [&](RasterPassBuilder& builder, Data& data) {
                data.source = builder.readTexture(
                    previous,
                    rhi::ImageAspect::Color,
                    RgSubresourceRange::mip(mip == 0 ? 0 : mip - 1));
                texture = builder.writeColor(
                    0,
                    texture,
                    rhi::LoadOp::DontCare,
                    rhi::StoreOp::Store,
                    {},
                    RgSubresourceRange::mip(mip));
            },
            [pipeline, width, height](RasterContext& context, const Data& data) {
                const gpu::RenderMipPushParams push{
                    context.sampledSlot(data.source), width, height, 0};
                context.bindPipeline(pipeline);
                context.pushConstants(push);
                context.draw(3);
            });
    }
    return MipChainOutputs{texture, count};
}
} // namespace ar::render
