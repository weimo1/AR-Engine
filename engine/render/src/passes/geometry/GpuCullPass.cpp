#include "passes/geometry/GpuCullPass.h"

#include <algorithm>
#include "params/GeometryParams.h"

namespace ar::render {

std::expected<void, core::Error> GpuCullPass::prepare(PassPrepareContext& ctx) {
    auto shader = ctx.shaders().getOrLoad("render_scene_cull.comp");
    if (!shader) {
        return std::unexpected(shader.error());
    }
    rhi::ComputePipelineDesc desc{};
    desc.computeShader = *shader;
    desc.debugName = "SceneCull";
    auto pipeline = ctx.pipelines().getOrCreateComputePipeline(desc);
    if (!pipeline) {
        return std::unexpected(pipeline.error());
    }
    m_pipeline = *pipeline;
    return {};
}

void GpuCullPass::release() noexcept {
    m_pipeline = {};
}

GpuCullOutputs GpuCullPass::addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const {
    const auto commands = graph.createBuffer(
        "CullCommands", RgBufferDesc{(std::max)(20ull, 20ull * inputs.capacity)});
    const auto counts = graph.createBuffer("CullCounts", RgBufferDesc{8u});
    struct ClearData {
        RgTransferBuffer counts;
    };
    RgBuffer cleared{};
    static_cast<void>(graph.addTransferPass<ClearData>(
        "CullClear",
        [&](TransferPassBuilder& builder, ClearData& data) {
            auto written = builder.writeBuffer(counts);
            cleared = written.buffer;
            data.counts = written.token;
        },
        [](TransferContext& ctx, const ClearData& data) {
            ctx.fillBuffer(data.counts, 0u, 8u, 0u);
        }));
    struct CullData {
        RgBufferRead instances;
        RgBufferRead frame;
        RgBufferWrite commands;
        RgBufferWrite counts;
    };
    GpuCullOutputs outputs{};
    const auto pipeline = m_pipeline;
    static_cast<void>(graph.addComputePass<CullData>(
        "GpuCull",
        [&](ComputePassBuilder& builder, CullData& data) {
            data.instances = builder.readBuffer(inputs.instances);
            data.frame = builder.readBuffer(inputs.frame);
            const auto commandWrite = builder.writeBuffer(commands);
            const auto countWrite = builder.readWriteBuffer(cleared);
            data.commands = commandWrite.token;
            data.counts = countWrite.token;
            outputs.commands = commandWrite.buffer;
            outputs.counts = countWrite.buffer;
        },
        [pipeline, inputs](ComputeContext& ctx, const CullData& data) {
            gpu::RenderCullPushParams push{};
            push.instancesSlot = ctx.bufferSlot(data.instances);
            push.frameSlot = ctx.bufferSlot(data.frame);
            push.commandsSlot = ctx.bufferSlot(data.commands);
            push.countsSlot = ctx.bufferSlot(data.counts);
            push.instanceCount = inputs.instanceCount;
            push.capacity = inputs.capacity;
            ctx.bindPipeline(pipeline);
            ctx.pushConstants(push);
            if (inputs.instanceCount != 0u) {
                ctx.dispatchThreads(inputs.instanceCount, 1u, 1u, 64u);
            }
        }));
    return outputs;
}

} // namespace ar::render
