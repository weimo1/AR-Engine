#include "passes/geometry/GpuCullPass.h"

#include <algorithm>
#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "params/GeometryParams.h"
#include "passes/common/CheckedGraphPass.h"
#include "passes/common/PassInputContracts.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

namespace {
constexpr std::uint64_t kIndirectCommandStrideBytes = sizeof(SceneDrawCommand);
constexpr std::uint64_t kCullCountBufferBytes = 8u;
} // namespace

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

std::expected<GpuCullOutputs, core::Error>
GpuCullPass::addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const {
    if (!m_pipeline.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GpuCullPass requires successful prepare"});
    }
    constexpr std::string_view kPass = "GpuCullPass";
    if (const auto ok = requireBufferElements<gpu::FrameGpu>(graph, kPass, "frame", inputs.frame);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<gpu::InstanceGpu>(
            graph, kPass, "instances", inputs.instances, inputs.instanceCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    const auto commands = graph.createBuffer(
        "CullCommands",
        RgBufferDesc{(std::max)(kIndirectCommandStrideBytes,
                                kIndirectCommandStrideBytes * inputs.capacity)});
    const auto counts = graph.createBuffer("CullCounts", RgBufferDesc{kCullCountBufferBytes});
    struct ClearData {
        RgTransferBuffer counts;
    };
    RgBuffer cleared{};
    const auto clearPass = addCheckedTransferPass<ClearData>(
        graph,
        "CullClear",
        [&](TransferPassBuilder& builder, ClearData& data) {
            auto written = builder.writeBuffer(counts);
            cleared = written.buffer;
            data.counts = written.token;
        },
        [](TransferContext& ctx, const ClearData& data) {
            ctx.fillBuffer(data.counts, 0u, kCullCountBufferBytes, 0u);
        });
    if (!clearPass) {
        return std::unexpected(clearPass.error());
    }
    struct CullData {
        RgBufferRead instances;
        RgBufferRead frame;
        RgBufferWrite commands;
        RgBufferWrite counts;
    };
    GpuCullOutputs outputs{};
    const auto pipeline = m_pipeline;
    const auto cullPass = addCheckedComputePass<CullData>(
        graph,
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
        });
    if (!cullPass) {
        return std::unexpected(cullPass.error());
    }
    return outputs;
}

} // namespace ar::render
