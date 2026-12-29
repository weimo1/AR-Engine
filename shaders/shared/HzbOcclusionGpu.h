// Single-source GPU diagnostic DTOs for T140 conservative HZB occlusion query (std430).
#ifndef AR_SHADERS_SHARED_HZB_OCCLUSION_GPU_H
#define AR_SHADERS_SHARED_HZB_OCCLUSION_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Decision / reject reason codes written to HzbOcclusionResultGpu::rejectReason.
#if defined(__cplusplus)
inline constexpr ar_uint kHzbReasonOccluded = 0u;
inline constexpr ar_uint kHzbReasonVisibleDepth = 1u;
inline constexpr ar_uint kHzbReasonBackground = 2u;
inline constexpr ar_uint kHzbReasonNearClipOrBehind = 3u;
inline constexpr ar_uint kHzbReasonFarOrInvalidDepth = 4u;
inline constexpr ar_uint kHzbReasonPartialOffscreen = 5u;
inline constexpr ar_uint kHzbReasonEmptyOrDegenerateRect = 6u;
inline constexpr ar_uint kHzbReasonInvalidInstance = 7u;
inline constexpr ar_uint kHzbReasonFrustumCulled = 8u;
inline constexpr ar_uint kHzbReasonRecoveredRetest = 9u;
inline constexpr ar_uint kTwoPassForceMainSlot = 0xFFFFFFFFu;
inline constexpr ar_uint kTwoPassStateCulled = 0u;
inline constexpr ar_uint kTwoPassStateMain = 1u;
inline constexpr ar_uint kTwoPassStateRetest = 2u;
#else
const uint kHzbReasonOccluded = 0u;
const uint kHzbReasonVisibleDepth = 1u;
const uint kHzbReasonBackground = 2u;
const uint kHzbReasonNearClipOrBehind = 3u;
const uint kHzbReasonFarOrInvalidDepth = 4u;
const uint kHzbReasonPartialOffscreen = 5u;
const uint kHzbReasonEmptyOrDegenerateRect = 6u;
const uint kHzbReasonInvalidInstance = 7u;
const uint kHzbReasonFrustumCulled = 8u;
const uint kHzbReasonRecoveredRetest = 9u;
const uint kTwoPassForceMainSlot = 0xFFFFFFFFu;
const uint kTwoPassStateCulled = 0u;
const uint kTwoPassStateMain = 1u;
const uint kTwoPassStateRetest = 2u;
#endif

// Per-instance conservative HZB occlusion diagnostic output (std430, 64 bytes).
AR_GPU_STRUCT(HzbOcclusionResultGpu) {
    ar_vec4 projectedRectPx;    // offset 0:  [minX, minY, endX, endY) integer pixel bounds
    ar_float nearestDepth;      // offset 16: max(z/w) across 8 corners (Reverse-Z nearest)
    ar_float furthestDepth;     // offset 20: min(HZB) across all covered texels at selectedMip
    ar_uint selectedMip;        // offset 24: chosen HZB mip level
    ar_uint visibility;         // offset 28: 1 = visible / conservatively kept, 0 = occluded
    ar_uint rejectReason;       // offset 32: kHzbReason* code
    ar_uint coveredTexelCount;  // offset 36: exact texels sampled at selectedMip
    ar_uint pad0;               // offset 40: 16-byte alignment padding
    ar_uint pad1;               // offset 44: 16-byte alignment padding
    ar_uvec4 texelBounds;       // offset 48: (firstX, firstY, lastX, lastY) inclusive at selectedMip
};

// Aggregate counters for T140 HZB occlusion query diagnostics (std430, 16 bytes).
AR_GPU_STRUCT(HzbOcclusionSummaryGpu) {
    ar_uint testedCount;           // offset 0
    ar_uint occludedCount;         // offset 4
    ar_uint visibleDepthCount;     // offset 8  (visible due to depth >= furthest)
    ar_uint conservativeKeepCount; // offset 12 (kept due to background/near/offscreen/invalid)
};

// Async profiler counters for T141/T142/T143 GPU occlusion culling (std430, 32 bytes).
// Separate from 8-byte CullCounts so indirect draw count offset +4 stays untouched.
AR_GPU_STRUCT(HzbCullStatsGpu) {
    ar_uint totalInstances;      // offset 0
    ar_uint frustumVisible;      // offset 4
    ar_uint occlusionCulled;     // offset 8
    ar_uint conservativeVisible; // offset 12
    ar_uint mainVisible;         // offset 16
    ar_uint retested;            // offset 20
    ar_uint recovered;           // offset 24
    ar_uint finalVisible;        // offset 28
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<HzbOcclusionResultGpu>,
    "HzbOcclusionResultGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(HzbOcclusionResultGpu) == 64u, "HzbOcclusionResultGpu size == 64 B");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, projectedRectPx) == 0u, "projectedRectPx");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, nearestDepth) == 16u, "nearestDepth");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, furthestDepth) == 20u, "furthestDepth");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, selectedMip) == 24u, "selectedMip");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, visibility) == 28u, "visibility");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, rejectReason) == 32u, "rejectReason");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, coveredTexelCount) == 36u, "coveredTexelCount");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, pad0) == 40u, "pad0");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, pad1) == 44u, "pad1");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionResultGpu, texelBounds) == 48u, "texelBounds");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<HzbOcclusionSummaryGpu>,
    "HzbOcclusionSummaryGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(HzbOcclusionSummaryGpu) == 16u, "HzbOcclusionSummaryGpu size == 16 B");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionSummaryGpu, testedCount) == 0u, "testedCount");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionSummaryGpu, occludedCount) == 4u, "occludedCount");
AR_GPU_STATIC_ASSERT(offsetof(HzbOcclusionSummaryGpu, visibleDepthCount) == 8u, "visibleDepthCount");
AR_GPU_STATIC_ASSERT(
    offsetof(HzbOcclusionSummaryGpu, conservativeKeepCount) == 12u, "conservativeKeepCount");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<HzbCullStatsGpu>, "HzbCullStatsGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(HzbCullStatsGpu) == 32u, "HzbCullStatsGpu size == 32 B");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, totalInstances) == 0u, "totalInstances");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, frustumVisible) == 4u, "frustumVisible");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, occlusionCulled) == 8u, "occlusionCulled");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, conservativeVisible) == 12u, "conservativeVisible");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, mainVisible) == 16u, "mainVisible");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, retested) == 20u, "retested");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, recovered) == 24u, "recovered");
AR_GPU_STATIC_ASSERT(offsetof(HzbCullStatsGpu, finalVisible) == 28u, "finalVisible");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_HZB_OCCLUSION_GPU_H
