// Single-source GPU DTOs for T145 SDSM Adaptive Range Cascaded Shadow Maps (std430).
// Shared by C++23 host code, GLSL compute shaders, and tools/shader_reflect.
#ifndef AR_SHADERS_SHARED_SDSM_GPU_H
#define AR_SHADERS_SHARED_SDSM_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

#if defined(__cplusplus)
inline constexpr ar_uint kSdsmInvalidMinDeviceZBits = 0xFFFFFFFFu;
inline constexpr ar_uint kSdsmInvalidMaxDeviceZBits = 0u;

// Control flags passed from CPU in CascadePrepareParamsGpu::configMeta.w
inline constexpr ar_uint kSdsmCtrlResetHistory = 1u << 0u;
inline constexpr ar_uint kSdsmCtrlFreezeRange = 1u << 1u;
inline constexpr ar_uint kSdsmCtrlVisualizeCascades = 1u << 2u;
inline constexpr ar_uint kSdsmCtrlReverseZ = 1u << 3u;
inline constexpr ar_uint kSdsmCtrlHasValidPrevHistory = 1u << 4u;

// Status flags emitted by CascadePreparePass in ShadowRangeHistoryGpu::meta.z &
// SdsmReadbackStatsGpu::meta.y
inline constexpr ar_uint kSdsmFlagFallbackToFixed = 1u << 0u;
inline constexpr ar_uint kSdsmFlagUsedTransparentBounds = 1u << 1u;
inline constexpr ar_uint kSdsmFlagFrozen = 1u << 2u;
inline constexpr ar_uint kSdsmFlagExpanded = 1u << 3u;
inline constexpr ar_uint kSdsmFlagShrunk = 1u << 4u;
inline constexpr ar_uint kSdsmFlagHeldByHysteresis = 1u << 5u;
#else
const uint kSdsmInvalidMinDeviceZBits = 0xFFFFFFFFu;
const uint kSdsmInvalidMaxDeviceZBits = 0u;

const uint kSdsmCtrlResetHistory = 1u << 0u;
const uint kSdsmCtrlFreezeRange = 1u << 1u;
const uint kSdsmCtrlVisualizeCascades = 1u << 2u;
const uint kSdsmCtrlReverseZ = 1u << 3u;
const uint kSdsmCtrlHasValidPrevHistory = 1u << 4u;

const uint kSdsmFlagFallbackToFixed = 1u << 0u;
const uint kSdsmFlagUsedTransparentBounds = 1u << 1u;
const uint kSdsmFlagFrozen = 1u << 2u;
const uint kSdsmFlagExpanded = 1u << 3u;
const uint kSdsmFlagShrunk = 1u << 4u;
const uint kSdsmFlagHeldByHysteresis = 1u << 5u;
#endif

// Output of SceneDepthRangePass (16 bytes, std430).
// IEEE-754 positive floats in (0, 1] preserve strict monotonic ordering under floatBitsToUint.
AR_GPU_STRUCT(SceneDepthRangeGpu) {
    ar_uint minDeviceZBits;  // offset 0  (smallest valid deviceZ bits -> farthest in Reverse-Z)
    ar_uint maxDeviceZBits;  // offset 4  (largest valid deviceZ bits -> nearest in Reverse-Z)
    ar_uint validPixelCount; // offset 8  (count of pixels with 0 < depth <= 1 and finite)
    ar_uint flags;           // offset 12 (reserved)
};

// Cross-frame adaptive depth range history owned by ShadowRangeHistoryStore (32 bytes, std430).
AR_GPU_STRUCT(ShadowRangeHistoryGpu) {
    ar_vec4 effectiveRange; // offset 0  (x=effNear, y=effFar, z=rawNear, w=rawFar)
    ar_uvec4 meta;          // offset 16 (x=validHistory(0/1), y=holdFramesRemaining, z=statusFlags,
                            //            w=validPixelCount)
};

// Optional async readback telemetry produced by CascadePreparePass (64 bytes, std430).
// Never read synchronously on the rendering path.
AR_GPU_STRUCT(SdsmReadbackStatsGpu) {
    ar_vec4 rawAndEffectiveRange; // offset 0  (x=rawNear, y=rawFar, z=effNear, w=effFar)
    ar_vec4 splitFar;             // offset 16 (cascade 0..3 splitFar in linear view meters)
    ar_vec4 worldTexelSize;       // offset 32 (cascade 0..3 world texel size in meters)
    ar_uvec4 meta;                // offset 48 (x=validPixelCount, y=statusFlags, z=cascadeCount,
                                  //            w=holdFramesRemaining)
};

// Per-view CPU-uploaded parameters for CascadePreparePass (352 bytes, std430).
AR_GPU_STRUCT(CascadePrepareParamsGpu) {
    ar_mat4 invView;              // offset 0   (unjittered camera inverse view)
    ar_mat4 invUnjitteredProj;    // offset 64  (unjittered camera inverse projection)
    ar_mat4 lightBasisView;       // offset 128 (origin-anchored orthonormal light rotation)
    ar_mat4 invLightBasisView;    // offset 192 (transpose of lightBasisView)
    ar_vec4 lightDirAndSceneMaxZ; // offset 256 (xyz=normalized light forward, w=sceneMaxZ_LS)
    ar_vec4 cameraClipAndShadow;  // offset 272 (x=camNear, y=camFar, z=maxShadowDist, w=lambda)
    ar_vec4 biasAndFilter;        // offset 288 (x=normalBiasTexels, y=depthBias, z=pcfRadius,
                                  //             w=cascadeBlendFraction)
    ar_vec4 adaptiveAndFade;      // offset 304 (x=farFadeFraction, y=rangePadding, z=shrinkRate,
                                  //             w=minRangeSpan)
    ar_vec4 transparentBounds;    // offset 320 (x=transMinZ, y=transMaxZ, z=hasSceneBounds(0/1),
                                  //             w=hasTransparentBounds(0/1))
    ar_uvec4 configMeta;          // offset 336 (x=cascadeCount, y=resolution, z=hysteresisFrames,
                                  //             w=controlFlags)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<SceneDepthRangeGpu>, "SceneDepthRangeGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(SceneDepthRangeGpu) == 16u, "SceneDepthRangeGpu size must be 16 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(SceneDepthRangeGpu, minDeviceZBits) == 0u, "SceneDepthRangeGpu::minDeviceZBits");
AR_GPU_STATIC_ASSERT(
    offsetof(SceneDepthRangeGpu, maxDeviceZBits) == 4u, "SceneDepthRangeGpu::maxDeviceZBits");
AR_GPU_STATIC_ASSERT(
    offsetof(SceneDepthRangeGpu, validPixelCount) == 8u, "SceneDepthRangeGpu::validPixelCount");
AR_GPU_STATIC_ASSERT(offsetof(SceneDepthRangeGpu, flags) == 12u, "SceneDepthRangeGpu::flags");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<ShadowRangeHistoryGpu>,
    "ShadowRangeHistoryGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(ShadowRangeHistoryGpu) == 32u, "ShadowRangeHistoryGpu size must be 32 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowRangeHistoryGpu, effectiveRange) == 0u,
    "ShadowRangeHistoryGpu::effectiveRange");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowRangeHistoryGpu, meta) == 16u, "ShadowRangeHistoryGpu::meta");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<SdsmReadbackStatsGpu>,
    "SdsmReadbackStatsGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(SdsmReadbackStatsGpu) == 64u, "SdsmReadbackStatsGpu size must be 64 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(SdsmReadbackStatsGpu, rawAndEffectiveRange) == 0u,
    "SdsmReadbackStatsGpu::rawAndEffectiveRange");
AR_GPU_STATIC_ASSERT(
    offsetof(SdsmReadbackStatsGpu, splitFar) == 16u, "SdsmReadbackStatsGpu::splitFar");
AR_GPU_STATIC_ASSERT(
    offsetof(SdsmReadbackStatsGpu, worldTexelSize) == 32u, "SdsmReadbackStatsGpu::worldTexelSize");
AR_GPU_STATIC_ASSERT(offsetof(SdsmReadbackStatsGpu, meta) == 48u, "SdsmReadbackStatsGpu::meta");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<CascadePrepareParamsGpu>,
    "CascadePrepareParamsGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(CascadePrepareParamsGpu) == 352u, "CascadePrepareParamsGpu size must be 352 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, invView) == 0u, "CascadePrepareParamsGpu::invView");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, invUnjitteredProj) == 64u,
    "CascadePrepareParamsGpu::invUnjitteredProj");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, lightBasisView) == 128u,
    "CascadePrepareParamsGpu::lightBasisView");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, invLightBasisView) == 192u,
    "CascadePrepareParamsGpu::invLightBasisView");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, lightDirAndSceneMaxZ) == 256u,
    "CascadePrepareParamsGpu::lightDirAndSceneMaxZ");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, cameraClipAndShadow) == 272u,
    "CascadePrepareParamsGpu::cameraClipAndShadow");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, biasAndFilter) == 288u,
    "CascadePrepareParamsGpu::biasAndFilter");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, adaptiveAndFade) == 304u,
    "CascadePrepareParamsGpu::adaptiveAndFade");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, transparentBounds) == 320u,
    "CascadePrepareParamsGpu::transparentBounds");
AR_GPU_STATIC_ASSERT(
    offsetof(CascadePrepareParamsGpu, configMeta) == 336u, "CascadePrepareParamsGpu::configMeta");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_SDSM_GPU_H
