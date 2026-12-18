#include "passes/geometry/GeometryDrawPlan.h"

#include <algorithm>
#include <string>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "passes/common/PassInputContracts.h"

namespace ar::render {

std::expected<GeometryDrawPlan, core::Error> buildGeometryDrawPlan(
    RenderGraph& graph,
    std::string_view passName,
    const SceneGeometryInputs& inputs,
    IndirectDrawCaps caps,
    GeometryDrawOptions options) {
    const bool requireMaterials = options.requireMaterials;
    if (inputs.instanceCount != 0u) {
        if (inputs.vertexCount == 0u) {
            return std::unexpected(
                makeContractError(passName, "vertexCount", "> 0 when instanceCount > 0", "0"));
        }
        if (inputs.indexCount == 0u) {
            return std::unexpected(
                makeContractError(passName, "indexCount", "> 0 when instanceCount > 0", "0"));
        }
        if (requireMaterials && inputs.materialCount == 0u) {
            return std::unexpected(
                makeContractError(passName, "materialCount", "> 0 when instanceCount > 0", "0"));
        }
    }

    if (const auto ok = requireBufferElements<PackedStaticVertex>(
            graph, passName, "vertices", inputs.vertices, inputs.vertexCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<std::uint32_t>(
            graph, passName, "indices", inputs.indices, inputs.indexCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (const auto ok = requireBufferElements<gpu::InstanceGpu>(
            graph, passName, "instances", inputs.instances, inputs.instanceCount);
        !ok) {
        return std::unexpected(ok.error());
    }
    if (requireMaterials) {
        if (const auto ok = requireBufferElements<gpu::MaterialGpu>(
                graph, passName, "materials", inputs.materials, inputs.materialCount);
            !ok) {
            return std::unexpected(ok.error());
        }
        if (!inputs.materialTextures.valid()) {
            return std::unexpected(makeContractError(
                passName, "materialTextures", "valid bindless texture group", "invalid handle"));
        }
    }

    GeometryDrawPlan plan{};
    if (inputs.indirect) {
        if (!caps.supported || caps.maxDrawIndirectCount == 0u) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidState,
                    core::ErrorStage::Capability,
                    std::string(passName) + " indexed indirect count is unavailable"});
        }
        if (inputs.indirectDrawCount.has_value() && *inputs.indirectDrawCount > inputs.capacity) {
            return std::unexpected(makeContractError(
                passName,
                "indirectDrawCount",
                "<= capacity (" + std::to_string(inputs.capacity) + ")",
                std::to_string(*inputs.indirectDrawCount)));
        }
        // Only treat explicitly-omitted counts (!valid()) or counts exceeding maxDrawIndirectCount
        // as BatchedIndirect. A valid-but-stale/cross-graph counts handle stays on IndirectCount
        // so requireBufferBytes rejects it instead of silently degrading.
        const bool batchedKnownIndirect = inputs.indirectDrawCount.has_value() &&
                                          (*inputs.indirectDrawCount > caps.maxDrawIndirectCount ||
                                           !inputs.indirect->counts.valid());

        if (const auto ok = requireBufferElements<SceneDrawCommand>(
                graph, passName, "indirect.commands", inputs.indirect->commands, inputs.capacity);
            !ok) {
            return std::unexpected(ok.error());
        }

        if (batchedKnownIndirect) {
            plan.mode = GeometryDrawMode::BatchedIndirect;
            plan.indirectCommands = inputs.indirect->commands;
            plan.drawCount = *inputs.indirectDrawCount;
            plan.capacity = inputs.capacity;
            plan.maxBatchSize = caps.maxDrawIndirectCount;
        } else {
            if (inputs.capacity > caps.maxDrawIndirectCount) {
                return std::unexpected(
                    core::Error{
                        core::ErrorCategory::InvalidArguments,
                        core::ErrorStage::Capability,
                        std::string(passName) +
                            " indirect capacity exceeds device maxDrawIndirectCount"});
            }
            if (const auto ok = requireBufferBytes(
                    graph,
                    passName,
                    "indirect.counts",
                    inputs.indirect->counts,
                    kIndirectCountBufferBytes);
                !ok) {
                return std::unexpected(ok.error());
            }
            plan.mode = GeometryDrawMode::IndirectCount;
            plan.indirectCommands = inputs.indirect->commands;
            plan.indirectCounts = inputs.indirect->counts;
            plan.capacity = inputs.capacity;
            plan.maxBatchSize = caps.maxDrawIndirectCount;
        }
        return plan;
    }

    for (const auto& draw : inputs.directDraws) {
        if (draw.firstIndex > inputs.indexCount ||
            draw.indexCount > inputs.indexCount - draw.firstIndex ||
            draw.firstInstance > inputs.instanceCount ||
            draw.instanceCount > inputs.instanceCount - draw.firstInstance) {
            return std::unexpected(makeContractError(
                passName,
                "directDraws",
                "draw index/instance range inside geometry",
                "out of range"));
        }
    }

    plan.mode = GeometryDrawMode::Direct;
    const auto drawsToFreeze =
        inputs.instanceCount != 0u ? inputs.directDraws : std::span<const SceneDrawCommand>{};
    auto copied = graph.copyToFrame(drawsToFreeze, passName);
    if (!copied) {
        return std::unexpected(std::move(copied.error()));
    }
    plan.frozenDirectDraws = *copied;
    return plan;
}

GeometryDrawBindings
declareGeometryDrawPlan(RasterPassBuilder& builder, const GeometryDrawPlan& plan) {
    GeometryDrawBindings bindings{};
    bindings.mode = plan.mode;
    bindings.drawCount = plan.drawCount;
    bindings.capacity = plan.capacity;
    bindings.maxBatchSize = plan.maxBatchSize;
    switch (plan.mode) {
    case GeometryDrawMode::Direct:
        bindings.directDraws = plan.frozenDirectDraws;
        break;
    case GeometryDrawMode::BatchedIndirect:
        bindings.commands = builder.useIndirectBuffer(plan.indirectCommands);
        break;
    case GeometryDrawMode::IndirectCount:
        bindings.commands = builder.useIndirectBuffer(plan.indirectCommands);
        bindings.counts = builder.useIndirectBuffer(plan.indirectCounts);
        break;
    }
    return bindings;
}

void recordGeometryDrawPlan(RasterContext& ctx, const GeometryDrawBindings& bindings) {
    switch (bindings.mode) {
    case GeometryDrawMode::Direct:
        for (const auto& draw : ctx.readArray(bindings.directDraws)) {
            ctx.drawIndexed(
                draw.indexCount,
                draw.instanceCount,
                draw.firstIndex,
                draw.vertexOffset,
                draw.firstInstance);
        }
        break;
    case GeometryDrawMode::BatchedIndirect: {
        std::uint32_t offset = 0u;
        while (offset < bindings.drawCount) {
            const std::uint32_t chunk =
                (std::min)(bindings.maxBatchSize, bindings.drawCount - offset);
            ctx.drawIndexedIndirect(
                bindings.commands,
                static_cast<std::uint64_t>(offset) * kIndirectCommandStrideBytes,
                chunk,
                static_cast<std::uint32_t>(kIndirectCommandStrideBytes));
            offset += chunk;
        }
        break;
    }
    case GeometryDrawMode::IndirectCount:
        if (bindings.capacity != 0u) {
            ctx.drawIndexedIndirectCount(
                bindings.commands,
                0u,
                bindings.counts,
                kIndirectEmittedCountOffsetBytes,
                bindings.capacity,
                static_cast<std::uint32_t>(kIndirectCommandStrideBytes));
        }
        break;
    }
}

} // namespace ar::render
