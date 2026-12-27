#include "passes/geometry/GpuCullPass.h"

#include <utility>

#include "FrameGpu.h"
#include "InstanceGpu.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

CullOutput GpuCullPass::render(RenderContext& ctx, const CullInput& input) const {
    if (auto ok = requireBufferElements<gpu::FrameGpu>(
            ctx.graph(), "GpuCullPass", "frame", input.camera.rg());
        !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }
    if (auto ok = requireBufferElements<gpu::InstanceGpu>(
            ctx.graph(), "GpuCullPass", "instances", input.instances.rg(), input.instanceCount);
        !ok) {
        ctx.fail(std::move(ok.error()));
        return {};
    }

    auto commands = ctx.createBuffer<SceneDrawCommand>("CullCommands", input.commandCapacity);
    auto counts = ctx.createBuffer<CullCounts>("CullCounts", 1u);
    std::string clearLabel;
    if (!input.labelPrefix.empty()) {
        clearLabel.assign(input.labelPrefix);
        clearLabel.append("Clear");
    }
    ctx.clear(
        counts,
        0u,
        clearLabel.empty() ? std::string_view{"CullClear"} : std::string_view{clearLabel});

    using CullPush = gpu::RenderCullPushParams;
    auto cull = ctx.compute(m_cull);
    if (!input.labelPrefix.empty()) {
        cull.label(input.labelPrefix);
    }
    CullPush params{};
    params.instanceCount = input.instanceCount;
    params.capacity = input.commandCapacity;

    cull.bindBuffer(&CullPush::instancesSlot, input.instances, input.instanceCount);
    cull.bindBuffer(&CullPush::frameSlot, input.camera);
    cull.writeBuffer(&CullPush::commandsSlot, commands.overwrite(), input.commandCapacity);
    cull.readWriteBuffer(&CullPush::countsSlot, counts.readWrite(), 1u);
    cull.pushConstants(params);
    cull.dispatchThreads(input.instanceCount, 1u, 1u);

    return {.commands = commands.current(), .counts = counts.current()};
}

std::expected<void, core::Error> GpuCullPass::prepare(PassPrepareContext& ctx) {
    ComputeProgram<gpu::RenderCullPushParams> next{};
    auto ok = prepareComputeStages(ctx, {next.stage("render_scene_cull.comp")});
    if (!ok) {
        return ok;
    }
    m_cull = next;
    return {};
}

void GpuCullPass::release() noexcept {
    m_cull.reset();
}

std::expected<GpuCullOutputs, core::Error>
GpuCullPass::addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const {
    if (!m_cull.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "GpuCullPass requires successful prepare"});
    }
    auto result = buildEffect<CullOutput>(graph, "GpuCullPass", {}, [&](RenderContext& ctx) {
        return render(
            ctx,
            CullInput{
                .instances = ctx.buffer(inputs.instances),
                .camera = ctx.buffer(inputs.frame),
                .instanceCount = inputs.instanceCount,
                .commandCapacity = inputs.capacity,
                .labelPrefix = inputs.labelPrefix,
            });
    });
    if (!result) {
        return std::unexpected(std::move(result.error()));
    }
    return GpuCullOutputs{result->commands.rg(), result->counts.rg()};
}

} // namespace ar::render
