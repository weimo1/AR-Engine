#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string_view>

#include "core/Error.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/PassContext.h"
#include "render/graph/RenderGraph.h"
#include "render/graph/RenderGraphTypes.h"
#include "render/scene/StaticSceneDrawData.h"
#include "rhi/Pipeline.h"

namespace ar::render {

// Shared PackedStaticVertex vertex-input layouts (eliminates repeated byte-offset tables across
// GBuffer, Shadow, TransparentForward, and OitAccumulation).
[[nodiscard]] inline rhi::VertexInputLayout packedStaticVertexInput() {
    rhi::VertexInputLayout input{};
    input.bindings = {{0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    input.attributes = {
        {0u,
         0u,
         rhi::Format::Rgb32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, position))},
        {1u,
         0u,
         rhi::Format::Rg32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, uv))},
        {2u,
         0u,
         rhi::Format::Rgb32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, normal))},
        {3u,
         0u,
         rhi::Format::Rgba32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, tangent))}};
    return input;
}

[[nodiscard]] inline rhi::VertexInputLayout packedPositionVertexInput() {
    rhi::VertexInputLayout input{};
    input.bindings = {{0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    input.attributes = {
        {0u,
         0u,
         rhi::Format::Rgb32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, position))}};
    return input;
}

[[nodiscard]] inline rhi::VertexInputLayout packedPositionUvVertexInput() {
    rhi::VertexInputLayout input{};
    input.bindings = {{0u, sizeof(PackedStaticVertex), rhi::VertexInputRate::PerVertex}};
    input.attributes = {
        {0u,
         0u,
         rhi::Format::Rgb32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, position))},
        {1u,
         0u,
         rhi::Format::Rg32Float,
         static_cast<std::uint32_t>(offsetof(PackedStaticVertex, uv))}};
    return input;
}

inline constexpr std::uint64_t kIndirectCommandStrideBytes = sizeof(SceneDrawCommand);
inline constexpr std::uint64_t kIndirectCountBufferBytes = 8u;
inline constexpr std::uint64_t kIndirectEmittedCountOffsetBytes = 4u;

enum class GeometryDrawMode : std::uint8_t {
    Direct = 0u,
    BatchedIndirect = 1u,
    IndirectCount = 2u,
};

struct IndirectDrawCaps {
    bool supported = false;
    std::uint32_t maxDrawIndirectCount = 0u;
};

struct GeometryDrawOptions {
    bool requireMaterials = false;
};

// Short-lived decision value built once during graph setup.
struct GeometryDrawPlan {
    GeometryDrawMode mode = GeometryDrawMode::Direct;
    RgBuffer indirectCommands{};
    RgBuffer indirectCounts{};
    FrameArray<SceneDrawCommand> frozenDirectDraws{};
    std::uint32_t drawCount = 0u;
    std::uint32_t capacity = 0u;
    std::uint32_t maxBatchSize = 0u;
};

// PassData-owned tokens declared during setup and consumed during record.
struct GeometryDrawBindings {
    GeometryDrawMode mode = GeometryDrawMode::Direct;
    RgIndirectBuffer commands{};
    RgIndirectBuffer counts{};
    FrameArray<SceneDrawCommand> directDraws{};
    std::uint32_t drawCount = 0u;
    std::uint32_t capacity = 0u;
    std::uint32_t maxBatchSize = 0u;
};

// Validates geometry buffers (and optional materials), chooses Direct / BatchedIndirect /
// IndirectCount once, and freezes direct draw commands into the graph frame arena when enabled.
[[nodiscard]] std::expected<GeometryDrawPlan, core::Error> buildGeometryDrawPlan(
    RenderGraph& graph,
    std::string_view passName,
    const SceneGeometryInputs& inputs,
    IndirectDrawCaps caps,
    GeometryDrawOptions options = {});

// Declares only the indirect buffers required by the chosen plan mode.
[[nodiscard]] GeometryDrawBindings
declareGeometryDrawPlan(RasterPassBuilder& builder, const GeometryDrawPlan& plan);

// Records draw commands for the chosen plan mode.
void recordGeometryDrawPlan(RasterContext& ctx, const GeometryDrawBindings& bindings);

} // namespace ar::render
