#include "render/RenderPasses.h"
#include "core/Hash.h"

namespace ar::render {
std::expected<void, core::Error> TrianglePass::prepare(
    PassPrepareContext& ctx,
    rhi::Format format,
    std::span<const std::uint32_t> vertex,
    std::span<const std::uint32_t> fragment) {
    const auto vh = core::hashBytes(std::as_bytes(vertex));
    const auto fh = core::hashBytes(std::as_bytes(fragment));
    if (m_vertex.valid() && (vh != m_vertexHash || fh != m_fragmentHash)) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "TrianglePass shader words changed after preparation"});
    }
    if (!m_vertex.valid()) {
        rhi::ShaderMeta vs{};
        vs.debugId = "Triangle/vertex";
        vs.stage = rhi::ShaderStage::Vertex;
        auto v = ctx.shaders().createFromSpirv(vertex, vs);
        if (!v) {
            return std::unexpected(v.error());
        }
        rhi::ShaderMeta fs{};
        fs.debugId = "Triangle/fragment";
        fs.stage = rhi::ShaderStage::Fragment;
        fs.colorOutputCount = 1;
        auto f = ctx.shaders().createFromSpirv(fragment, fs);
        if (!f) {
            ctx.shaders().destroy(*v);
            return std::unexpected(f.error());
        }
        m_vertex = *v;
        m_fragment = *f;
        m_vertexHash = vh;
        m_fragmentHash = fh;
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = m_vertex;
    desc.fragmentShader = m_fragment;
    desc.colorFormatCount = 1;
    desc.colorFormats[0] = format;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.debugName = "Triangle";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    m_pipeline = *pipeline;
    m_format = format;
    return {};
}
std::expected<RgTexture, core::Error>
TrianglePass::addToGraph(RenderGraph& graph, RgTexture output, rhi::ClearColorValue clear) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "TrianglePass requires prepare"});
    }
    const auto target = graph.textureDesc(output);
    if (!target || target->format != m_format || target->width == 0 || target->height == 0 ||
        target->type != rhi::ImageType::Image2D || target->mipLevels != 1 ||
        target->arrayLayers != 1 || target->samples != rhi::SampleCount::Count1) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "TrianglePass incompatible output"});
    }
    const auto pipeline = m_pipeline;
    const auto extent = rhi::Extent2D{target->width, target->height};
    graph.addRasterPass<int>(
        "Triangle",
        [&](RasterPassBuilder& b, int&) {
            output = b.writeColor(0, output, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
        },
        [pipeline, extent](RasterContext& ctx, const int&) {
            // Legacy triangle SPIR-V uses positive-height viewport coordinates.
            ctx.setViewport({0, 0, float(extent.width), float(extent.height), 0, 1});
            ctx.bindPipeline(pipeline);
            ctx.draw(3);
        });
    return output;
}
} // namespace ar::render
