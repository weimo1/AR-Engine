// Single-source directional light, shadow transform, and IBL environment index DTO (128 bytes).
#ifndef AR_SHADERS_SHARED_LIGHT_GPU_H
#define AR_SHADERS_SHARED_LIGHT_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_CONST(ar_uint, kMaxLocalLights, 64u);
AR_GPU_CONST(ar_uint, kLocalLightKindPoint, 0u);
AR_GPU_CONST(ar_uint, kLocalLightKindSpot, 1u);

AR_GPU_STRUCT(LightGpu) {
    ar_vec4
        directionAndIntensity; // offset 0  (xyz = normalized world dir toward light, w = intensity)
    ar_vec4 colorAndShadowBias; // offset 16 (rgb = linear radiance color, w = normal bias)
    ar_mat4 lightViewProj;      // offset 32 (world -> directional shadow clip)
    ar_uvec4 shadowAndEnvSlots; // offset 96 (x = shadowDepthSlot, y = shadowSamplerSlot, z =
                                // irradianceSlot, w = specularSlot)
    ar_vec4 envParams; // offset 112 (x = brdfLutSlotBits, y = skyboxSlotBits, z = maxSpecularMip, w
                       // = envIntensity)
};

// Bounded punctual light DTO (Point / Spot) following glTF KHR_lights_punctual (64 bytes, std430).
// World space: positionAndRange.xyz is world position, directionAndCosOuter.xyz is unit world
// propagation direction (local -Z transformed by node world matrix), intensity is candela (lm/sr).
AR_GPU_STRUCT(LocalLightGpu) {
    ar_vec4 positionAndRange; // offset 0  (xyz = world position, w = finite positive range)
    ar_vec4
        directionAndCosOuter;  // offset 16 (xyz = unit world propagation dir, w = cos(outerCone))
    ar_vec4 colorAndIntensity; // offset 32 (rgb = linear color, w = candela intensity)
    ar_float cosInner;         // offset 48 (cos(innerCone), strictly > cosOuter for Spot)
    ar_uint kind;              // offset 52 (0 = Point, 1 = Spot)
    ar_uint enabled;           // offset 56 (0 = disabled, 1 = enabled)
    ar_uint pad0;              // offset 60 (zero)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(std::is_trivially_copyable_v<LightGpu>, "LightGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(LightGpu) == 128u, "LightGpu size must be 128 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(LightGpu, directionAndIntensity) == 0u,
    "LightGpu::directionAndIntensity offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LightGpu, colorAndShadowBias) == 16u, "LightGpu::colorAndShadowBias offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LightGpu, lightViewProj) == 32u, "LightGpu::lightViewProj offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LightGpu, shadowAndEnvSlots) == 96u, "LightGpu::shadowAndEnvSlots offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, envParams) == 112u, "LightGpu::envParams offset mismatch");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<LocalLightGpu>, "LocalLightGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(LocalLightGpu) == 64u, "LocalLightGpu size must be 64 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(LocalLightGpu, positionAndRange) == 0u,
    "LocalLightGpu::positionAndRange offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LocalLightGpu, directionAndCosOuter) == 16u,
    "LocalLightGpu::directionAndCosOuter offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LocalLightGpu, colorAndIntensity) == 32u,
    "LocalLightGpu::colorAndIntensity offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LocalLightGpu, cosInner) == 48u, "LocalLightGpu::cosInner offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LocalLightGpu, kind) == 52u, "LocalLightGpu::kind offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(LocalLightGpu, enabled) == 56u, "LocalLightGpu::enabled offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LocalLightGpu, pad0) == 60u, "LocalLightGpu::pad0 offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_LIGHT_GPU_H
