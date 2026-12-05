#include "render/ScenePasses.h"
#include "render/StaticSceneDrawData.h"
#include "MaterialGpu.h"
#include "FrameGpu.h"
#include "PushConstants.h"
namespace ar::render {
std::expected<void, core::Error>
StaticPreviewPass::prepare(PassPrepareContext& ctx, rhi::Format format) {
    auto vertex = ctx.shaders().getOrLoad("render_static_preview.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_static_preview.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.vertexInput.bindings = {{0, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    desc.vertexInput.attributes = {
        {0, 0, rhi::Format::Rgb32Float, 0}, {1, 0, rhi::Format::Rg32Float, 12}};
    desc.colorFormatCount = 1;
    desc.colorFormats[0] = format;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.debugName = "StaticPreview";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    if (!m_sampler.valid()) {
        auto binding =
            ctx.binding().registerSampler(ctx.samplers().preset(rhi::SamplerPreset::PointRepeat));
        if (!binding) {
            return std::unexpected(binding.error());
        }
        m_sampler = binding->handle;
        m_samplerSlot = binding->shaderIndex;
    }
    m_pipeline = *pipeline;
    m_format = format;
    return {};
}
void StaticPreviewPass::release(rhi::BindingSystem& bindings) noexcept {
    if (m_sampler.valid()) {
        bindings.unregister(m_sampler);
    }
    m_sampler = {};
    m_samplerSlot = 0;
    m_pipeline = {};
    m_format = rhi::Format::Undefined;
}
std::expected<RgTexture, core::Error> StaticPreviewPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& inputs,
    RgTexture output,
    rhi::ClearColorValue clear) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "StaticPreviewPass requires prepare"});
    }
    const auto hasBytes = [&](RgBuffer b, std::uint64_t bytes) {
        auto n = graph.bufferSize(b);
        return n && *n >= bytes;
    };
    const auto target = graph.textureDesc(output);
    if (target && target->format == m_format && target->width > 0 && target->height > 0 &&
        target->type == rhi::ImageType::Image2D && target->arrayLayers == 1 &&
        target->mipLevels == 1 && target->samples == rhi::SampleCount::Count1 &&
        inputs.instanceCount == 0 && inputs.directDraws.empty() && !inputs.indirect) {
        graph.addRasterPass<int>(
            "StaticPreview",
            [&](RasterPassBuilder& b, int&) {
                output = b.writeColor(0, output, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
            },
            [](RasterContext&, const int&) {});
        return output;
    }
    if (!target || target->format != m_format || target->width == 0 || target->height == 0 ||
        target->type != rhi::ImageType::Image2D || target->arrayLayers != 1 ||
        target->mipLevels != 1 || target->samples != rhi::SampleCount::Count1 || inputs.indirect ||
        !inputs.materialTextures.valid() ||
        !hasBytes(
            inputs.vertices, std::uint64_t{inputs.vertexCount} * sizeof(PackedStaticVertex)) ||
        !hasBytes(inputs.indices, std::uint64_t{inputs.indexCount} * 4) ||
        !hasBytes(
            inputs.instances, std::uint64_t{inputs.instanceCount} * sizeof(gpu::InstanceGpu)) ||
        !hasBytes(
            inputs.materials, std::uint64_t{inputs.materialCount} * sizeof(gpu::MaterialGpu)) ||
        !hasBytes(inputs.frame, sizeof(gpu::FrameGpu))) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "StaticPreviewPass invalid output or geometry"});
    }
    for (const auto& draw : inputs.directDraws) {
        if (draw.firstIndex > inputs.indexCount ||
            draw.indexCount > inputs.indexCount - draw.firstIndex ||
            draw.firstInstance > inputs.instanceCount ||
            draw.instanceCount > inputs.instanceCount - draw.firstInstance) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "StaticPreviewPass direct draw range outside geometry"});
        }
    }
    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances, materials, frame;
    };
    const auto pipeline = m_pipeline;
    const auto sampler = m_samplerSlot;
    graph.addRasterPass<Data>(
        "StaticPreview",
        [&](RasterPassBuilder& b, Data& d) {
            d.vertices = b.useVertexBuffer(inputs.vertices);
            d.indices = b.useIndexBuffer(inputs.indices);
            d.instances = b.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            d.materials = b.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            d.frame = b.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            b.readBindlessGroup(inputs.materialTextures);
            output = b.writeColor(0, output, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
        },
        [pipeline, sampler, draws = inputs.directDraws](RasterContext& ctx, const Data& d) {
            gpu::RenderGeometryPushParams push{};
            push.instancesSlot = ctx.bufferSlot(d.instances);
            push.materialsSlot = ctx.bufferSlot(d.materials);
            push.frameSlot = ctx.bufferSlot(d.frame);
            push.samplerSlot = sampler;
            const auto area = ctx.renderArea();
            ctx.setViewport(
                {float(area.offset.x),
                 float(area.offset.y) + float(area.extent.height),
                 float(area.extent.width),
                 -float(area.extent.height),
                 0,
                 1});
            ctx.bindPipeline(pipeline);
            ctx.bindVertexBuffer(0, d.vertices);
            ctx.bindIndexBuffer(d.indices);
            ctx.pushConstants(push);
            for (const auto& draw : draws) {
                ctx.drawIndexed(
                    draw.indexCount,
                    draw.instanceCount,
                    draw.firstIndex,
                    draw.vertexOffset,
                    draw.firstInstance);
            }
        });
    return output;
}
} // namespace ar::render
