#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "MaterialGpu.h"
#include "core/Math.h"
#include "render/frame/RenderPipelineTypes.h"

namespace ar::render {

struct TransparentSortResult {
    std::vector<TransparentDraw> draws;
    std::uint32_t totalCount = 0u;
    std::uint32_t visibleCount = 0u;
    std::uint32_t drawCount = 0u;
    double cullAndClassifyMs = 0.0;
    // Populated ONLY when sortFarToNear == true (SortedAlpha); nullopt when sorting is skipped
    // (OIT).
    std::optional<double> sortMs{};
};

// Frustum-culls Blend instances against clipFromWorld and orders surviving draws in a single
// unified far-to-near list (camera-space -viewPos.z descending, tie-breaking on objectId then
// instance index). Never buckets globally by pipeline state.
[[nodiscard]] TransparentSortResult cullAndSortTransparentDraws(
    std::span<const gpu::InstanceGpu> instances,
    std::span<const std::uint64_t> objectIds,
    std::span<const gpu::MaterialGpu> materials,
    const glm::mat4& viewFromWorld,
    const glm::mat4& clipFromWorld,
    bool sortFarToNear = true);

} // namespace ar::render
