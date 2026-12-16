#pragma once

#include <array>
#include <span>
#include <vector>

#include "render/scene/StaticSceneDraw.h"
#include "render/scene/StaticSceneDrawData.h"

namespace ar::render {

// Builds reusable per-instance culling records from packed scene draw data so per-frame CPU
// frustum culling operates over a compact, contiguous array with zero allocations.
[[nodiscard]] std::vector<CpuCullInstance>
buildCpuCullInstances(const StaticSceneDrawData& scene);

// Tests local AABBs against the 6 Reverse-Z clip half-spaces of (scaleX(viewProj, inverseAspect) *
// modelMatrix), matching shaders/static_indirect.comp exactly. Writes up to outCommands.size()
// visible draw commands while still reporting the true unclamped visibleCount.
[[nodiscard]] StaticCpuCullResult cullStaticSceneCpu(
    std::span<const CpuCullInstance> instances,
    const std::array<float, 16>& clipFromWorld,
    float inverseAspect,
    std::span<IndexedIndirectDrawCommand> outCommands) noexcept;

} // namespace ar::render
