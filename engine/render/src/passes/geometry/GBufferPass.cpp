#include "passes/geometry/GBufferPass.h"
#include "InstanceGpu.h"

#include <array>
#include "FrameGpu.h"
#include "MaterialGpu.h"
#include "params/GeometryParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/PassInputContracts.h"
#include "passes/geometry/GeometryDrawPlan.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

std::expected<void, core::Error>
GBufferPass::prepare(PassPrepareContext& ctx, std::optional<std::uint32_t> sharedSamplerSlot) {
    if (!sharedSamplerSlot.has_value() && ctx.sharedSamplers() != nullptr &&
        ctx.sharedSamplers()->valid()) {
        sharedSamplerSlot = ctx.sharedSamplers()->materialRepeat;
    }
    if (sharedSamplerSlot.has_value() && *sharedSamplerSlot == 0u) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GBufferPass shared sampler slot must be non-zero"});
    }
    auto vertex = ctx.shaders().getOrLoad("render_scene_gbuffer.vert");
    if (!vertex) {
        return std::unexpected(vertex.error());
    }
    auto fragment = ctx.shaders().getOrLoad("render_scene_gbuffer.frag");
    if (!fragment) {
        return std::unexpected(fragment.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *vertex;
    desc.fragmentShader = *fragment;
    desc.vertexInput.bindings = {{0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    desc.vertexInput.attributes = {
        {0u, 0u, rhi::Format::Rgb32Float, 0u},
        {1u, 0u, rhi::Format::Rg32Float, 12u},
        {2u, 0u, rhi::Format::Rgb32Float, 20u},
        {3u, 0u, rhi::Format::Rgba32Float, 32u}};
    desc.colorFormatCount = 4u;
    desc.colorFormats[0] = rhi::Format::Rgba8Unorm;
    desc.colorFormats[1] = rhi::Format::Rgba16Float;
    desc.colorFormats[2] = rhi::Format::Rg8Unorm;
    desc.colorFormats[3] = rhi::Format::Rgba16Float;
    desc.depthFormat = rhi::Format::D32Sfloat;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.depthStencil = {true, true, rhi::CompareOp::GreaterOrEqual};
    desc.debugName = "SceneGBuffer";
    auto pipeline = ctx.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    if (sharedSamplerSlot.has_value()) {
        if (m_sampler.valid()) {
            ctx.binding().unregister(m_sampler);
            m_sampler = {};
        }
        m_samplerSlot = *sharedSamplerSlot;
    } else if (!m_sampler.valid()) {
        const auto sampler = ctx.samplers().preset(rhi::SamplerPreset::LinearAnisoRepeat);
        auto registered = ctx.binding().registerSampler(sampler);
        if (!registered) {
            return std::unexpected(registered.error());
        }
        m_sampler = registered->handle;
        m_samplerSlot = registered->shaderIndex;
    }
    m_pipeline = *pipeline;
    m_maxIndirectDraws = ctx.caps().maxDrawIndirectCount;
    m_supportsIndirect = ctx.caps().supportsMultiDrawIndirect &&
                         ctx.caps().supportsMultiDrawIndirectCount &&
                         ctx.caps().supportsDrawIndirectFirstInstance;
    return {};
}

std::expected<GBufferOutputs, core::Error> GBufferPass::addToGraph(
    RenderGraph& graph, const SceneGeometryInputs& inputs, rhi::Extent2D extent) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GBufferPass requires successful prepare"});
    }
    constexpr std::string_view kPass = "GBufferPass";
    if (const auto ok = requireNonEmptyExtent(kPass, "extent", extent); !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<gpu::FrameGpu>(graph, kPass, "frame", inputs.frame);
        !ok) {
        return std::unexpected(ok.error());
    }
    auto drawPlan = buildGeometryDrawPlan(
        graph, kPass, inputs, IndirectDrawCaps{m_supportsIndirect, m_maxIndirectDraws}, true);
    if (!drawPlan) {
        return std::unexpected(std::move(drawPlan.error()));
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    const auto texture = [&](const char* name, rhi::Format format) {
        RgTextureDesc desc{};
        desc.width = extent.width;
        desc.height = extent.height;
        desc.format = format;
        return graph.createTexture(name, desc);
    };
    GBufferOutputs targets{
        texture("BaseColor", rhi::Format::Rgba8Unorm),
        texture("Normal", rhi::Format::Rgba16Float),
        texture("Material", rhi::Format::Rg8Unorm),
        texture("EmissiveAo", rhi::Format::Rgba16Float),
        texture("Depth", rhi::Format::D32Sfloat)};
    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances, materials, frame;
        GeometryDrawBindings draws;
    };
    GBufferOutputs written{};
    const auto pipeline = m_pipeline;
    const auto samplerSlot = m_samplerSlot;
    const auto passResult = addCheckedRasterPass<Data>(
        graph,
        "GBuffer",
        [&](RasterPassBuilder& builder, Data& data) {
            data.vertices = builder.useVertexBuffer(inputs.vertices);
            data.indices = builder.useIndexBuffer(inputs.indices);
            data.instances = builder.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            data.materials = builder.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            data.frame = builder.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            builder.readBindlessGroup(inputs.materialTextures);
            data.draws = declareGeometryDrawPlan(builder, *drawPlan);
            written.baseColor = builder.writeColor(
                0u,
                targets.baseColor,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.F, 0.F, 0.F, 0.F}});
            written.normal = builder.writeColor(
                1u,
                targets.normal,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.F, 0.F, 0.F, 0.F}});
            written.material = builder.writeColor(
                2u,
                targets.material,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.F, 0.F, 0.F, 0.F}});
            written.emissiveAo = builder.writeColor(
                3u,
                targets.emissiveAo,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearColorValue{{0.F, 0.F, 0.F, 1.F}});
            written.depth = builder.writeDepth(targets.depth);
        },
        [pipeline, samplerSlot](RasterContext& ctx, const Data& data) {
            gpu::RenderGeometryPushParams push{};
            push.instancesSlot = ctx.bufferSlot(data.instances);
            push.materialsSlot = ctx.bufferSlot(data.materials);
            push.frameSlot = ctx.bufferSlot(data.frame);
            push.samplerSlot = samplerSlot;
            // FrameGpu uses the existing unflipped GBuffer projection. Preserve the project's
            // negative-height viewport convention at this raster boundary.
            const auto area = ctx.renderArea();
            ctx.setViewport(
                rhi::Viewport{
                    static_cast<float>(area.offset.x),
                    static_cast<float>(area.offset.y) + static_cast<float>(area.extent.height),
                    static_cast<float>(area.extent.width),
                    -static_cast<float>(area.extent.height),
                    0.F,
                    1.F});
            ctx.bindPipeline(pipeline);
            ctx.bindVertexBuffer(0u, data.vertices);
            ctx.bindIndexBuffer(data.indices);
            ctx.pushConstants(push);
            recordGeometryDrawPlan(ctx, data.draws);
        });
    if (!passResult) {
        return std::unexpected(passResult.error());
    }
    return written;
}

void GBufferPass::release(rhi::BindingSystem& binding) noexcept {
    if (m_sampler.valid()) {
        binding.unregister(m_sampler);
    }
    m_sampler = {};
    m_samplerSlot = 0u;
    m_pipeline = {};
}

} // namespace ar::render
