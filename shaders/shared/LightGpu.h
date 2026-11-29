// Single-source directional light, shadow transform, and IBL environment index DTO (128 bytes).
#ifndef AR_SHADERS_SHARED_LIGHT_GPU_H
#define AR_SHADERS_SHARED_LIGHT_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_STRUCT(LightGpu) {
    ar_vec4 directionAndIntensity; // offset 0  (xyz = normalized world dir toward light, w = intensity)
    ar_vec4 colorAndShadowBias;    // offset 16 (rgb = linear radiance color, w = normal bias)
    ar_mat4 lightViewProj;         // offset 32 (world -> directional shadow clip)
    ar_uvec4 shadowAndEnvSlots;    // offset 96 (x = shadowDepthSlot, y = shadowSamplerSlot, z = irradianceSlot, w = specularSlot)
    ar_vec4 envParams;             // offset 112 (x = brdfLutSlotBits, y = skyboxSlotBits, z = maxSpecularMip, w = envIntensity)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(std::is_trivially_copyable_v<LightGpu>, "LightGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(LightGpu) == 128u, "LightGpu size must be 128 bytes");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, directionAndIntensity) == 0u, "LightGpu::directionAndIntensity offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, colorAndShadowBias) == 16u, "LightGpu::colorAndShadowBias offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, lightViewProj) == 32u, "LightGpu::lightViewProj offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, shadowAndEnvSlots) == 96u, "LightGpu::shadowAndEnvSlots offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(LightGpu, envParams) == 112u, "LightGpu::envParams offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_LIGHT_GPU_H
