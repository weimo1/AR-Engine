#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "FrameGpu.h"
#include "HzbOcclusionGpu.h"
#include "InstanceGpu.h"
#include "rhi/Types.h"

namespace ar::render {

// ============================================================================
// Independent pure-CPU HZB reference (test-only; 64-bit integer reduction &
// brute-force occlusion ground truth for GPU parity validation)
// ============================================================================

struct HzbCpuPyramid {
    rhi::Extent2D baseExtent{};
    std::vector<rhi::Extent2D> levelExtents{};
    std::vector<std::vector<float>> levels{};

    [[nodiscard]] std::uint32_t levelCount() const noexcept {
        return static_cast<std::uint32_t>(levels.size());
    }
};

[[nodiscard]] HzbCpuPyramid
buildHzbPyramidCpu(rhi::Extent2D extent, std::span<const float> depthMip0, bool closest = false);

[[nodiscard]] gpu::HzbOcclusionResultGpu queryHzbOcclusionCpu(
    const HzbCpuPyramid& furthestPyramid,
    const gpu::FrameGpu& frame,
    const gpu::InstanceGpu& instance,
    std::uint32_t rectGuardPixels = 1u,
    float depthBias = 0.0F,
    bool flippedYViewport = true) noexcept;

[[nodiscard]] float scanOriginalDepthMinCpu(
    rhi::Extent2D extent,
    std::span<const float> depthMip0,
    std::array<std::uint32_t, 4> pixelRect) noexcept;

} // namespace ar::render
