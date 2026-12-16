#ifndef AR_SHADERS_SHARED_PARAMS_LEGACY_PARITY_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_LEGACY_PARITY_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Display / tone-mapping parity pass push parameters (32 bytes).
AR_GPU_PUSH_STRUCT(DisplayPushParams) {
    ar_uint hdrImageSlot;      // offset 0
    ar_uint linearSamplerSlot; // offset 4
    ar_uint debugMode;         // offset 8
    ar_uint flags;             // offset 12
    ar_float exposureScale;    // offset 16
    ar_float gamma;            // offset 20
    ar_float pad0;             // offset 24
    ar_float pad1;             // offset 28
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<DisplayPushParams>,
    "DisplayPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(DisplayPushParams) == 32u, "DisplayPushParams size must be 32 bytes");
AR_GPU_STATIC_ASSERT(
    sizeof(DisplayPushParams) <= kMaxPushConstantsBytes, "DisplayPushParams exceeds 128B budget");
AR_GPU_STATIC_ASSERT(
    offsetof(DisplayPushParams, hdrImageSlot) == 0u, "DisplayPushParams::hdrImageSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(DisplayPushParams, exposureScale) == 16u, "DisplayPushParams::exposureScale offset");
#endif

// Shadow comparison + environment cubemap parity parameters (48 bytes).
AR_GPU_PUSH_STRUCT(ShadowCubePushParams) {
    ar_uint shadowDepthSlot;   // offset 0
    ar_uint shadowSamplerSlot; // offset 4
    ar_uint envCubeSlot;       // offset 8
    ar_uint envSamplerSlot;    // offset 12
    ar_float refDepth;         // offset 16
    ar_float envMip;           // offset 20
    ar_float shadowWeight;     // offset 24
    ar_float pad0;             // offset 28
    ar_vec4 sampleDirAndPad;   // offset 32 (xyz = cubemap dir, w = unused)
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<ShadowCubePushParams>,
    "ShadowCubePushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(ShadowCubePushParams) == 48u, "ShadowCubePushParams size must be 48 bytes");
AR_GPU_STATIC_ASSERT(
    sizeof(ShadowCubePushParams) <= kMaxPushConstantsBytes,
    "ShadowCubePushParams exceeds 128B budget");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCubePushParams, shadowDepthSlot) == 0u,
    "ShadowCubePushParams::shadowDepthSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCubePushParams, refDepth) == 16u, "ShadowCubePushParams::refDepth offset");
AR_GPU_STATIC_ASSERT(
    offsetof(ShadowCubePushParams, sampleDirAndPad) == 32u,
    "ShadowCubePushParams::sampleDirAndPad offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_LEGACY_PARITY_PARAMS_H
