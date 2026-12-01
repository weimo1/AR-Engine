#include "render/ScenePasses.h"

#include <algorithm>
#include <cmath>
#include "PushConstants.h"
#include "render/StaticSceneDrawData.h"

namespace ar::render {
std::expected<void, core::Error> ShadowPass::prepare(PassPrepareContext& context) {
    auto shader = context.shaders().getOrLoad("render_scene_shadow.vert");
    if (!shader) {
        return std::unexpected(shader.error());
    }
    rhi::GraphicsPipelineDesc desc{};
    desc.vertexShader = *shader;
    desc.vertexInput.bindings = {{0, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    desc.vertexInput.attributes = {{0, 0, rhi::Format::Rgb32Float, 0}};
    desc.colorFormatCount = 0;
    desc.depthFormat = rhi::Format::D32Sfloat;
    desc.raster.cullMode = rhi::CullMode::None;
    desc.raster.depthBiasEnable = true;
    desc.raster.depthBiasConstantFactor = 1.5F;
    desc.raster.depthBiasSlopeFactor = 2.0F;
    desc.depthStencil = {true, true, rhi::CompareOp::LessOrEqual};
    desc.debugName = "SceneShadow";
    auto pipeline = context.pipelines().getOrCreateGraphicsPipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    m_pipeline = *pipeline;
    m_maxIndirectDraws = context.caps().maxDrawIndirectCount;
    m_supportsIndirect = context.caps().supportsMultiDrawIndirect &&
                         context.caps().supportsMultiDrawIndirectCount &&
                         context.caps().supportsDrawIndirectFirstInstance;
    return {};
}
std::expected<RgTexture, core::Error> ShadowPass::addToGraph(
    RenderGraph& graph,
    const SceneGeometryInputs& casters,
    const DirectionalShadowView& light) const {
    const auto invalid = [](const char* message) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message});
    };
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "ShadowPass requires successful prepare"});
    }
    const auto hasBytes = [&](RgBuffer buffer, std::uint64_t size) {
        auto extent = graph.bufferSize(buffer);
        return extent && *extent >= size;
    };
    if (light.resolution < kMinShadowResolution || light.resolution > kMaxShadowResolution ||
        !std::ranges::all_of(
            light.lightViewProj, [](float value) { return std::isfinite(value); }) ||
        (casters.instanceCount != 0 && (casters.vertexCount == 0 || casters.indexCount == 0)) ||
        !hasBytes(
            casters.vertices, std::uint64_t{casters.vertexCount} * sizeof(PackedStaticVertex)) ||
        !hasBytes(casters.indices, std::uint64_t{casters.indexCount} * sizeof(std::uint32_t)) ||
        !hasBytes(
            casters.instances, std::uint64_t{casters.instanceCount} * sizeof(gpu::InstanceGpu))) {
        return invalid("ShadowPass light or geometry extent is invalid");
    }
    const bool batchedKnownIndirect =
        casters.indirect && casters.indirectDrawCount.has_value() &&
        (*casters.indirectDrawCount > m_maxIndirectDraws || !casters.indirect->counts.valid());
    if (casters.indirect) {
        if (!m_supportsIndirect || m_maxIndirectDraws == 0) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Capability,
                    "ShadowPass indexed indirect count is unavailable"});
        }
        if (casters.indirectDrawCount.has_value() &&
            *casters.indirectDrawCount > casters.capacity) {
            return invalid("ShadowPass indirect draw count exceeds capacity");
        }
        if ((!batchedKnownIndirect && casters.capacity > m_maxIndirectDraws) ||
            !hasBytes(
                casters.indirect->commands,
                std::uint64_t{casters.capacity} * sizeof(SceneDrawCommand)) ||
            (!batchedKnownIndirect && !hasBytes(casters.indirect->counts, 8))) {
            return invalid("ShadowPass indirect capacity exceeds its buffer or device limit");
        }
    } else {
        for (const auto& draw : casters.directDraws) {
            if (draw.firstIndex > casters.indexCount ||
                draw.indexCount > casters.indexCount - draw.firstIndex ||
                draw.firstInstance > casters.instanceCount ||
                draw.instanceCount > casters.instanceCount - draw.firstInstance) {
                return invalid("ShadowPass direct draw is outside geometry");
            }
        }
    }
    RgTextureDesc desc{};
    desc.width = light.resolution;
    desc.height = light.resolution;
    desc.format = rhi::Format::D32Sfloat;
    const auto target = graph.createTexture("ShadowDepth", desc);
    struct Data {
        RgVertexBuffer vertices;
        RgIndexBuffer indices;
        RgBufferRead instances;
        RgIndirectBuffer commands, counts;
    };
    RgTexture output{};
    const auto pipeline = m_pipeline;
    const auto maxIndirectDraws = m_maxIndirectDraws;
    graph.addRasterPass<Data>(
        "Shadow",
        [&](RasterPassBuilder& builder, Data& data) {
            data.vertices = builder.useVertexBuffer(casters.vertices);
            data.indices = builder.useIndexBuffer(casters.indices);
            data.instances = builder.readBuffer(casters.instances, rhi::ShaderStage::Vertex);
            if (casters.indirect) {
                data.commands = builder.useIndirectBuffer(casters.indirect->commands);
                if (!batchedKnownIndirect) {
                    data.counts = builder.useIndirectBuffer(casters.indirect->counts);
                }
            }
            output = builder.writeDepth(
                target,
                rhi::LoadOp::Clear,
                rhi::StoreOp::Store,
                rhi::ClearDepthStencilValue{1.F, 0});
        },
        [pipeline, casters, light, maxIndirectDraws, batchedKnownIndirect](
            RasterContext& context, const Data& data) {
            gpu::RenderShadowPushParams push{};
            std::copy_n(light.lightViewProj.begin(), 16, &push.lightViewProj[0][0]);
            push.instancesSlot = context.bufferSlot(data.instances);
            // Standard-Z light projection uses a positive viewport, matching the consumer's
            // lightNdc.xy * 0.5 + 0.5. Main-view negative-height viewport is independent.
            const auto area = context.renderArea();
            context.setViewport(
                {static_cast<float>(area.offset.x),
                 static_cast<float>(area.offset.y),
                 static_cast<float>(area.extent.width),
                 static_cast<float>(area.extent.height),
                 0.F,
                 1.F});
            context.bindPipeline(pipeline);
            context.bindVertexBuffer(0, data.vertices);
            context.bindIndexBuffer(data.indices);
            context.pushConstants(push);
            if (casters.indirect) {
                if (batchedKnownIndirect) {
                    const std::uint32_t total = *casters.indirectDrawCount;
                    std::uint32_t offset = 0u;
                    while (offset < total) {
                        const std::uint32_t chunk = (std::min)(maxIndirectDraws, total - offset);
                        context.drawIndexedIndirect(
                            data.commands,
                            static_cast<std::uint64_t>(offset) * sizeof(SceneDrawCommand),
                            chunk,
                            sizeof(SceneDrawCommand));
                        offset += chunk;
                    }
                } else if (casters.capacity != 0) {
                    context.drawIndexedIndirectCount(
                        data.commands,
                        0,
                        data.counts,
                        4,
                        casters.capacity,
                        sizeof(SceneDrawCommand));
                }
            } else {
                for (const auto& draw : casters.directDraws) {
                    context.drawIndexed(
                        draw.indexCount,
                        draw.instanceCount,
                        draw.firstIndex,
                        draw.vertexOffset,
                        draw.firstInstance);
                }
            }
        });
    return output;
}
} // namespace ar::render
