#ifndef AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Directional shadow depth pass push parameters (80 bytes).
// Consumed by shaders/lighting/shadow.glsl (ShadowPass: opaque depth-only + alpha-mask cutout).
AR_GPU_PUSH_STRUCT(RenderShadowPushParams) {
    ar_mat4 lightViewProj; // [author] Standard-Z directional light clip matrix
    ar_uint instancesSlot; // [system] InstanceGpu[] SSBO slot
    ar_uint materialsSlot; // [system] MaterialGpu[] SSBO slot (0 for opaque depth-only)
    ar_uint samplerSlot;   // [system] Material sampler slot (0 for opaque depth-only)
    ar_uint pad0;          // [system] Padding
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

// Deferred PBR + Shadow + IBL + Local Lights + GTAO lighting push parameters (96 bytes).
// Consumed by shaders/lighting/render_deferred.frag (DeferredLightingPass).
AR_GPU_PUSH_STRUCT(RenderLightingPushParams) {
    ar_uint baseSlot;        // [system] GBuffer BaseColor (RGBA8Unorm)
    ar_uint normalSlot;      // [system] GBuffer ViewNormal (RGBA16F)
    ar_uint materialSlot;    // [system] GBuffer Metallic/Roughness (RG8Unorm)
    ar_uint emissiveSlot;    // [system] GBuffer Emissive + Material AO (RGBA16F)
    ar_uint depthSlot;       // [system] Main Reverse-Z depth (D32Sfloat)
    ar_uint frameSlot;       // [system] FrameGpu SSBO slot
    ar_uint lightSlot;       // [system] Directional LightGpu SSBO slot
    ar_uint shadowSlot;      // [system] Optional ShadowDepth D32 or 2DArray (flags bit 0 / bit 4)
    ar_uint irradianceSlot;  // [system] Optional IBL diffuse Cube (flags bit 1)
    ar_uint specularSlot;    // [system] Optional IBL prefiltered Cube (flags bit 1)
    ar_uint brdfSlot;        // [system] Optional IBL BRDF LUT 2D (flags bit 1)
    ar_uint localLightsSlot; // [system] Optional LocalLightGpu[] SSBO (localLightCount > 0)
    ar_uint linearSampler;   // [system] LinearMipClamp sampler slot
    ar_uint shadowSampler;   // [system] Shadow comparison sampler slot
    ar_uint flags; // [author] Feature bitmask: bit0=shadow, bit1=IBL, bit2=GTAO, bit3=GTAO debug,
                   //          bit4=CSM 2DArray, bit5=CSM cascade tint visualization
    ar_uint localLightCount;      // [author] Active local lights (0..kMaxLocalLights)
    ar_float depthBias;           // [author] Single shadow receiver depth bias (>= 0)
    ar_float pcfRadius;           // [author] Single shadow 3x3 PCF radius in shadow texels (>= 0)
    ar_float environmentRotation; // [author] IBL world-Y rotation in radians
    ar_uint gtaoSlot;             // [system] Optional full-res GTAO R8 visibility (flags bit 2)
    ar_uint shadowCascadeSlot;    // [system] Optional ShadowCascadeGpu SSBO (flags bit 4)
    ar_uint pad0;                 // [system] Padding to 96 bytes
    ar_uint pad1;                 // [system] Padding to 96 bytes
    ar_uint pad2;                 // [system] Padding to 96 bytes
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderLightingPushParams) == 96u, "RenderLightingPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, localLightsSlot) == 44u,
    "RenderLightingPushParams localLightsSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, localLightCount) == 60u,
    "RenderLightingPushParams localLightCount offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, depthBias) == 64u, "RenderLightingPushParams float offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderLightingPushParams, shadowCascadeSlot) == 80u,
    "RenderLightingPushParams shadowCascadeSlot offset");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderLightingPushParams) <= kMaxPushConstantsBytes, "RenderLightingPushParams budget");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_LIGHTING_PARAMS_H
