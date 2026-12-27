// Single-source directional 4-cascade CSM GPU buffer DTO (416 bytes, std430).
// Consumed by shaders/common/shadow.glsl in Deferred, Sorted Forward, and Weighted Blended OIT.
#ifndef AR_SHADERS_SHARED_SHADOW_CASCADE_GPU_H
#define AR_SHADERS_SHARED_SHADOW_CASCADE_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_CONST(ar_uint, kMaxShadowCascadesGpu, 4u);
AR_GPU_CONST(ar_uint, kShadowFlagEnabled, 1u);
AR_GPU_CONST(ar_uint, kShadowFlagCsm, 16u);
AR_GPU_CONST(ar_uint, kShadowFlagVisualizeCascades, 32u);

AR_GPU_STRUCT(ShadowCascadeGpu) {
    ar_uvec4 meta;  // offset 0   (x = cascadeCount [1..4], y = flags, z = resolution, w = pad)
    ar_vec4 params; // offset 16  (x = maxShadowDistance, y = farFadeStart, z = pcfRadiusTexels, w =
                    // cascadeBlendFraction)
    ar_mat4 lightViewProj[4]; // offset 32  (256 B: world -> cascade i Standard-Z clip)
    ar_vec4 splitAndBias[4];  // offset 288 (64 B: x = splitNear, y = splitFar, z = normalBiasWorld,
                              // w = depthBias)
    ar_vec4 texelAndBlend[4]; // offset 352 (64 B: x = worldTexelSize, y = invResolution, z =
                              // blendWidth, w = depthRange)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<ShadowCascadeGpu>, "ShadowCascadeGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(ShadowCascadeGpu) == 416u, "ShadowCascadeGpu size must be 416 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCascadeGpu, meta) == 0u, "ShadowCascadeGpu::meta offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCascadeGpu, params) == 16u, "ShadowCascadeGpu::params offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCascadeGpu, lightViewProj) == 32u,
    "ShadowCascadeGpu::lightViewProj offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCascadeGpu, splitAndBias) == 288u,
    "ShadowCascadeGpu::splitAndBias offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCascadeGpu, texelAndBlend) == 352u,
    "ShadowCascadeGpu::texelAndBlend offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_SHADOW_CASCADE_GPU_H
