#pragma once

#include <cstdint>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "core/Math.h"
#include "render/frame/RenderPipelineTypes.h"

namespace ar::render {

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

} // namespace ar::render
