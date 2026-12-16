#include "passes/geometry/GBufferPass.h"
#include "InstanceGpu.h"

#include <algorithm>
#include <array>
#include "FrameGpu.h"
#include "MaterialGpu.h"
#include "params/GeometryParams.h"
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
    const auto hasBytes = [&](RgBuffer buffer, std::uint64_t bytes) {
        const auto size = graph.bufferSize(buffer);
        return size && *size >= bytes;
    };
    if (extent.width == 0u || extent.height == 0u ||
        (inputs.instanceCount != 0u &&
         (inputs.vertexCount == 0u || inputs.indexCount == 0u || inputs.materialCount == 0u)) ||
        !hasBytes(
            inputs.vertices, std::uint64_t{inputs.vertexCount} * sizeof(PackedStaticVertex)) ||
        !hasBytes(inputs.indices, std::uint64_t{inputs.indexCount} * sizeof(std::uint32_t)) ||
        !hasBytes(
            inputs.instances, std::uint64_t{inputs.instanceCount} * sizeof(gpu::InstanceGpu)) ||
        !hasBytes(
            inputs.materials, std::uint64_t{inputs.materialCount} * sizeof(gpu::MaterialGpu)) ||
        !hasBytes(inputs.frame, sizeof(gpu::FrameGpu)) || !inputs.materialTextures.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "GBufferPass geometry buffer extent or texture group is invalid"});
    }
    const bool batchedKnownIndirect =
        inputs.indirect && inputs.indirectDrawCount.has_value() &&
        (*inputs.indirectDrawCount > m_maxIndirectDraws || !inputs.indirect->counts.valid());
    if (inputs.indirect) {
        if (!m_supportsIndirect || m_maxIndirectDraws == 0u) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Capability,
                    "GBufferPass indexed indirect count is unavailable"});
        }
        if (inputs.indirectDrawCount.has_value() && *inputs.indirectDrawCount > inputs.capacity) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "GBufferPass indirect draw count exceeds capacity"});
        }
        if (!batchedKnownIndirect && inputs.capacity > m_maxIndirectDraws) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Capability,
                    "GBufferPass indirect capacity exceeds device maxDrawIndirectCount"});
        }
        if (!hasBytes(
                inputs.indirect->commands,
                std::uint64_t{inputs.capacity} * sizeof(SceneDrawCommand)) ||
            (!batchedKnownIndirect && !hasBytes(inputs.indirect->counts, 8u))) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "GBufferPass indirect command capacity exceeds its buffer"});
        }
    } else {
        for (const auto& draw : inputs.directDraws) {
            if (draw.firstIndex > inputs.indexCount ||
                draw.indexCount > inputs.indexCount - draw.firstIndex ||
                draw.firstInstance > inputs.instanceCount ||
                draw.instanceCount > inputs.instanceCount - draw.firstInstance) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Validation,
                        "GBufferPass direct draw range is outside geometry"});
            }
        }
    }
    FrameArray<SceneDrawCommand> frozenDirectDraws{};
    if (!inputs.indirect) {
        auto copied = graph.copyToFrame(inputs.directDraws, "GBuffer");
        if (!copied) {
            return std::unexpected(std::move(copied.error()));
        }
        frozenDirectDraws = *copied;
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
        RgIndirectBuffer commands, counts;
        FrameArray<SceneDrawCommand> directDraws;
    };
    GBufferOutputs written{};
    const auto pipeline = m_pipeline;
    const auto samplerSlot = m_samplerSlot;
    const auto maxIndirectDraws = m_maxIndirectDraws;
    const bool isIndirect = inputs.indirect.has_value();
    const std::uint32_t indirectCapacity = inputs.capacity;
    const std::uint32_t indirectDrawCount = inputs.indirectDrawCount.value_or(0u);
    const std::uint16_t passId = graph.addRasterPass<Data>(
        "GBuffer",
        [&](RasterPassBuilder& builder, Data& data) {
            data.vertices = builder.useVertexBuffer(inputs.vertices);
            data.indices = builder.useIndexBuffer(inputs.indices);
            data.instances = builder.readBuffer(inputs.instances, rhi::ShaderStage::Vertex);
            data.materials = builder.readBuffer(inputs.materials, rhi::ShaderStage::Fragment);
            data.frame = builder.readBuffer(inputs.frame, rhi::ShaderStage::Vertex);
            builder.readBindlessGroup(inputs.materialTextures);
            if (isIndirect) {
                data.commands = builder.useIndirectBuffer(inputs.indirect->commands);
                if (!batchedKnownIndirect) {
                    data.counts = builder.useIndirectBuffer(inputs.indirect->counts);
                }
            } else {
                data.directDraws = frozenDirectDraws;
            }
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
        [pipeline,
         samplerSlot,
         maxIndirectDraws,
         isIndirect,
         batchedKnownIndirect,
         indirectCapacity,
         indirectDrawCount](RasterContext& ctx, const Data& data) {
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
            if (isIndirect) {
                if (batchedKnownIndirect) {
                    const std::uint32_t total = indirectDrawCount;
                    std::uint32_t offset = 0u;
                    while (offset < total) {
                        const std::uint32_t chunk = (std::min)(maxIndirectDraws, total - offset);
                        ctx.drawIndexedIndirect(
                            data.commands,
                            static_cast<std::uint64_t>(offset) * sizeof(SceneDrawCommand),
                            chunk,
                            sizeof(SceneDrawCommand));
                        offset += chunk;
                    }
                } else if (indirectCapacity != 0u) {
                    ctx.drawIndexedIndirectCount(
                        data.commands,
                        0u,
                        data.counts,
                        4u,
                        indirectCapacity,
                        sizeof(SceneDrawCommand));
                }
            } else {
                for (const auto& draw : ctx.readArray(data.directDraws)) {
                    ctx.drawIndexed(
                        draw.indexCount,
                        draw.instanceCount,
                        draw.firstIndex,
                        draw.vertexOffset,
                        draw.firstInstance);
                }
            }
        });
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    if (passId == kInvalidRgResourceId) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GBufferPass failed to register raster pass in RenderGraph"});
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
