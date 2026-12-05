#include "render/RenderPasses.h"

namespace ar::render {
namespace {

struct BindingSamplePushParams {
    std::uint32_t defaultTextureSlot = 0u;
    std::uint32_t slot1TextureSlot = 0u;
    std::uint32_t blueTextureSlot = 0u;
    std::uint32_t nearestSamplerSlot = 0u;
    std::uint32_t linearSamplerSlot = 0u;
};
static_assert(sizeof(BindingSamplePushParams) == 20u);

} // namespace

std::expected<void, core::Error>
BindingSamplePass::prepare(PassPrepareContext& ctx, rhi::Format format) {
    auto vertex = ctx.shaders().getOrLoad("render_binding_sample.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_binding_sample.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }

    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.colorFormatCount = 1u;
    desc.colorFormats[0] = format;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.debugName = "BindingSample";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }

    if (!m_nearestSampler.valid()) {
        auto nearest =
            ctx.binding().registerSampler(ctx.samplers().preset(rhi::SamplerPreset::PointClamp));
        if (!nearest) {
            return std::unexpected(nearest.error());
        }
        m_nearestSampler = nearest->handle;
        m_nearestSamplerSlot = nearest->shaderIndex;
    }
    if (!m_linearSampler.valid()) {
        auto linear =
            ctx.binding().registerSampler(ctx.samplers().preset(rhi::SamplerPreset::LinearClamp));
        if (!linear) {
            return std::unexpected(linear.error());
        }
        m_linearSampler = linear->handle;
        m_linearSamplerSlot = linear->shaderIndex;
    }

    m_pipeline = *pipeline;
    m_format = format;
    return {};
}

void BindingSamplePass::release(rhi::BindingSystem& bindings) noexcept {
    if (m_nearestSampler.valid()) {
        bindings.unregister(m_nearestSampler);
    }
    if (m_linearSampler.valid()) {
        bindings.unregister(m_linearSampler);
    }
    m_nearestSampler = {};
    m_linearSampler = {};
    m_nearestSamplerSlot = 0u;
    m_linearSamplerSlot = 0u;
    m_pipeline = {};
    m_format = rhi::Format::Undefined;
}

std::expected<RgTexture, core::Error> BindingSamplePass::addToGraph(
    RenderGraph& graph,
    const BindingSampleInputs& inputs,
    RgTexture output,
    rhi::ClearColorValue clear) const {
    if (!m_pipeline.valid() || !m_nearestSampler.valid() || !m_linearSampler.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "BindingSamplePass requires prepare"});
    }
    const auto target = graph.textureDesc(output);
    if (!target || target->format != m_format || target->width == 0u || target->height == 0u ||
        target->type != rhi::ImageType::Image2D || target->mipLevels != 1u ||
        target->arrayLayers != 1u || target->samples != rhi::SampleCount::Count1 ||
        !inputs.textures.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "BindingSamplePass invalid output or bindless texture group"});
    }

    const rhi::PipelineHandle pipeline = m_pipeline;
    const rhi::Extent2D extent{target->width, target->height};
    const BindingSamplePushParams push{
        inputs.defaultTextureSlot,
        inputs.slot1TextureSlot,
        inputs.blueTextureSlot,
        m_nearestSamplerSlot,
        m_linearSamplerSlot};

    graph.addRasterPass<int>(
        "BindingSample",
        [&](RasterPassBuilder& b, int&) {
            b.readBindlessGroup(inputs.textures);
            output = b.writeColor(0u, output, rhi::LoadOp::Clear, rhi::StoreOp::Store, clear);
        },
        [pipeline, extent, push](RasterContext& ctx, const int&) {
            ctx.setViewport({0.F, 0.F, float(extent.width), float(extent.height), 0.F, 1.F});
            ctx.bindPipeline(pipeline);
            ctx.pushConstants(push);
            ctx.draw(3u);
        });
    return output;
}

} // namespace ar::render
