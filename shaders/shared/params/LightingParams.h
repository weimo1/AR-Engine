#ifndef AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_PUSH_STRUCT(RenderShadowPushParams) {
    ar_mat4 lightViewProj;
    ar_uint instancesSlot;
    ar_uint materialsSlot;
    ar_uint samplerSlot;
    ar_uint pad0;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderShadowPushParams) == 80u, "RenderShadowPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderShadowPushParams, instancesSlot) == 64u,
    "RenderShadowPushParams instances offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderShadowPushParams, materialsSlot) == 68u,
    "RenderShadowPushParams materials offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderShadowPushParams, samplerSlot) == 72u, "RenderShadowPushParams sampler offset");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderShadowPushParams) <= kMaxPushConstantsBytes, "RenderShadowPushParams budget");
#endif

AR_GPU_PUSH_STRUCT(RenderLightingPushParams) {
    ar_uint baseSlot;
    ar_uint normalSlot;
    ar_uint materialSlot;
    ar_uint emissiveSlot;
    ar_uint depthSlot;
    ar_uint frameSlot;
    ar_uint lightSlot;
    ar_uint shadowSlot;
    ar_uint irradianceSlot;
    ar_uint specularSlot;
    ar_uint brdfSlot;
    ar_uint localLightsSlot;
    ar_uint linearSampler;
    ar_uint shadowSampler;
    ar_uint flags;
    ar_uint localLightCount;
    ar_float depthBias;
    ar_float pcfRadius;
    ar_float environmentRotation;
    ar_uint gtaoSlot;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderLightingPushParams) == 80u, "RenderLightingPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, localLightsSlot) == 44u,
    "RenderLightingPushParams localLightsSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, localLightCount) == 60u,
    "RenderLightingPushParams localLightCount offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, depthBias) == 64u, "RenderLightingPushParams float offset");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderLightingPushParams) <= kMaxPushConstantsBytes, "RenderLightingPushParams budget");
#endif

AR_GPU_PUSH_STRUCT(RenderGtaoDepthPushParams) {
    ar_uint sourceSlot;
    ar_uint frameSlot;
    ar_uint outputWidth;
    ar_uint outputHeight;
    ar_float radiusMeters;
    ar_float falloff;
    ar_uint level;
    ar_uint pad;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoDepthPushParams) == 32u, "GTAO depth parameters");
#endif

// Production Ground Truth Ambient Occlusion (GTAO) main pass push parameters (48 bytes).
AR_GPU_PUSH_STRUCT(RenderGtaoPushParams) {
    ar_uint depthSlot;     // offset 0
    ar_uint normalSlot;    // offset 4
    ar_uint frameSlot;     // offset 8
    ar_uint outputWidth;   // offset 12
    ar_uint outputHeight;  // offset 16
    ar_float radiusMeters; // offset 20
    ar_float strength;     // offset 24
    ar_float falloff;      // offset 28
    ar_uint sliceCount;    // offset 32
    ar_uint stepsPerSide;  // offset 36
    ar_uint mipDepthSlot;  // offset 40
    ar_uint maxDepthMip;   // offset 44
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoPushParams>,
    "RenderGtaoPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoPushParams) == 48u, "RenderGtaoPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoPushParams, radiusMeters) == 20u,
    "RenderGtaoPushParams radiusMeters offset");
#endif

// Production GTAO edge-preserving bilateral blur pass push parameters (32 bytes).
AR_GPU_PUSH_STRUCT(RenderGtaoBlurPushParams) {
    ar_uint rawAoSlot;    // offset 0
    ar_uint depthSlot;    // offset 4
    ar_uint normalSlot;   // offset 8
    ar_uint frameSlot;    // offset 12
    ar_uint outputWidth;  // offset 16
    ar_uint outputHeight; // offset 20
    ar_uint pad0;         // offset 24
    ar_uint pad1;         // offset 28
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoBlurPushParams>,
    "RenderGtaoBlurPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoBlurPushParams) == 32u, "RenderGtaoBlurPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoBlurPushParams, frameSlot) == 12u,
    "RenderGtaoBlurPushParams frameSlot offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H
