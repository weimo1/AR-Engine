#ifndef AR_SHADERS_SHARED_PARAMS_TRANSPARENCY_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_TRANSPARENCY_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Production RenderGraph Forward Transparent & OIT Accumulation push parameters (80 bytes).
AR_GPU_PUSH_STRUCT(RenderTransparentPushParams) {
    ar_uint instancesSlot;   // offset 0
    ar_uint materialsSlot;   // offset 4
    ar_uint frameSlot;       // offset 8
    ar_uint lightSlot;       // offset 12
    ar_uint localLightsSlot; // offset 16
    ar_uint shadowSlot;      // offset 20
    ar_uint irradianceSlot;  // offset 24
    ar_uint specularSlot;    // offset 28
    ar_uint brdfSlot;        // offset 32
    ar_uint materialSampler; // offset 36
    ar_uint linearSampler;   // offset 40
    ar_uint shadowSampler;   // offset 44
    ar_uint flags;           // offset 48 (bit0 = shadows, bit1 = IBL, bit4 = CSM, bit5 = CSM tint)
    ar_uint localLightCount; // offset 52
    ar_float depthBias;      // offset 56
    ar_float pcfRadius;      // offset 60
    ar_float environmentRotation; // offset 64
    ar_uint shadowCascadeSlot;    // offset 68 (ShadowCascadeGpu SSBO when flags bit 4 set)
    ar_float pad1;                // offset 72
    ar_float pad2;                // offset 76
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderTransparentPushParams>,
    "RenderTransparentPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderTransparentPushParams) == 80u, "RenderTransparentPushParams size");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderTransparentPushParams) <= kMaxPushConstantsBytes,
    "RenderTransparentPushParams budget");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, localLightsSlot) == 16u,
    "RenderTransparentPushParams localLightsSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, materialSampler) == 36u,
    "RenderTransparentPushParams materialSampler offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, flags) == 48u,
    "RenderTransparentPushParams flags offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, depthBias) == 56u,
    "RenderTransparentPushParams depthBias offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, environmentRotation) == 64u,
    "RenderTransparentPushParams environmentRotation offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTransparentPushParams, shadowCascadeSlot) == 68u,
    "RenderTransparentPushParams shadowCascadeSlot offset");
#endif

// Production Weighted Blended OIT fullscreen composite push parameters (16 bytes).
AR_GPU_PUSH_STRUCT(RenderOitCompositePushParams) {
    ar_uint accumSlot;     // offset 0
    ar_uint revealageSlot; // offset 4
    ar_uint pad0;          // offset 8
    ar_uint pad1;          // offset 12
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderOitCompositePushParams>,
    "RenderOitCompositePushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderOitCompositePushParams) == 16u, "RenderOitCompositePushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderOitCompositePushParams, revealageSlot) == 4u,
    "RenderOitCompositePushParams revealageSlot offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_TRANSPARENCY_PARAMS_H
