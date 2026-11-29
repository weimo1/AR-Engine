#pragma once
#include <cstdint>
#include <span>
#include <vector>
#include "InstanceGpu.h"
#include "render/RenderPasses.h"
#include "core/Math.h"

namespace ar::render {

// Matches the standard 20-byte indexed-indirect command layout.
struct SceneDrawCommand {
    std::uint32_t indexCount = 0u;
    std::uint32_t instanceCount = 1u;
    std::uint32_t firstIndex = 0u;
    std::int32_t vertexOffset = 0;
    std::uint32_t firstInstance = 0u;
};
static_assert(sizeof(SceneDrawCommand) == 20u);

struct CpuCullResult {
    std::uint32_t visibleCount = 0u;
    std::vector<SceneDrawCommand> commands;
};

// Owner-thread reference. Preserves source instance indices, including when capacity truncates
// the visible set. Bounds are local-space AABBs and clipFromWorld uses Vulkan's [0,w] depth.
[[nodiscard]] CpuCullResult cpuCullReference(
    std::span<const gpu::InstanceGpu> instances,
    const glm::mat4& clipFromWorld,
    std::uint32_t capacity);

struct GpuCullInputs {
    RgBuffer instances{};
    RgBuffer frame{};
    std::uint32_t instanceCount = 0u;
    std::uint32_t capacity = 0u;
};

struct GpuCullOutputs {
    RgBuffer commands{};
    RgBuffer counts{}; // visibleCount, emittedCommandCount
};

class GpuCullPass {
public:
    [[nodiscard]] std::expected<void, core::Error> prepare(PassPrepareContext& ctx);
    [[nodiscard]] GpuCullOutputs addToGraph(RenderGraph& graph, const GpuCullInputs& inputs) const;

private:
    rhi::PipelineHandle m_pipeline{};
};

} // namespace ar::render
