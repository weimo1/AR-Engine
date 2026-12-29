#pragma once

#include <array>
#include <span>

#include "FrameGpu.h"
#include "SdsmGpu.h"
#include "ShadowCascadeGpu.h"
#include "render/lighting/DirectionalShadow.h"
#include "rhi/Types.h"

namespace ar::render {

// ============================================================================
// Pure-CPU SDSM reference (test-only; matches scene_depth_range.glsl and
// render_cascade_prepare.comp formula-for-formula for GPU parity checks)
// ============================================================================

struct AdaptiveCascadeCpuResult {
    gpu::ShadowCascadeGpu cascade{};
    std::array<gpu::FrameGpu, kMaxShadowCascades> cascadeFrames{};
    gpu::ShadowRangeHistoryGpu nextHistory{};
    gpu::SdsmReadbackStatsGpu stats{};
};

[[nodiscard]] gpu::SceneDepthRangeGpu
computeSceneDepthRangeCpu(std::span<const float> depthPixels, rhi::Extent2D extent) noexcept;

[[nodiscard]] AdaptiveCascadeCpuResult prepareAdaptiveCascadesCpu(
    const gpu::CascadePrepareParamsGpu& params,
    const gpu::SceneDepthRangeGpu& depthRange,
    const gpu::ShadowRangeHistoryGpu& prevHistory) noexcept;

} // namespace ar::render
