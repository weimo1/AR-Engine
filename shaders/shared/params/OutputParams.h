#ifndef AR_SHADERS_SHARED_PARAMS_OUTPUT_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_OUTPUT_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Production RenderGraph DisplayPass push parameters (64 bytes):
// Supports HDR->Bloom->ToneMap(ACES/AgX/Reinhard/Neutral)->sRGB plus all 8 DebugView modes while
// consuming only the active pass's declared Bindless slots.
AR_GPU_PUSH_STRUCT(RenderDisplayPushParams) {
    ar_uint sourceImageSlot; // offset 0
    ar_uint depthImageSlot;  // offset 4
    ar_uint samplerSlot;     // offset 8
    ar_uint viewMode;        // offset 12
    ar_uint encodeSrgb;      // offset 16
    ar_float exposureEV;     // offset 20
    ar_float cameraNear;     // offset 24
    ar_float cameraFar;      // offset 28
    ar_uint outputWidth;     // offset 32
    ar_uint outputHeight;    // offset 36
    ar_uint bloomImageSlot;  // offset 40 (0 = disabled)
    ar_uint toneMapMode;     // offset 44 (0=ACES, 1=AgX, 2=Reinhard, 3=Neutral)
    ar_float bloomIntensity; // offset 48
    ar_uint pad0;            // offset 52
    ar_uint pad1;            // offset 56
    ar_uint pad2;            // offset 60
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderDisplayPushParams>,
    "RenderDisplayPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderDisplayPushParams) == 64u, "RenderDisplayPushParams size must be 64 bytes");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderDisplayPushParams) <= kMaxPushConstantsBytes,
    "RenderDisplayPushParams exceeds 128B budget");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderDisplayPushParams, sourceImageSlot) == 0u,
    "RenderDisplayPushParams::sourceImageSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderDisplayPushParams, encodeSrgb) == 16u,
    "RenderDisplayPushParams::encodeSrgb offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderDisplayPushParams, outputWidth) == 32u,
    "RenderDisplayPushParams::outputWidth offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderDisplayPushParams, bloomIntensity) == 48u,
    "RenderDisplayPushParams::bloomIntensity offset");
#endif

// Production RenderGraph OverlayPass push parameters (32 bytes):
// Dual-bit sRGB flags (bit0 = decode vertex color, bit1 = decode texel) + Bindless texture/sampler.
AR_GPU_PUSH_STRUCT(RenderOverlayPushParams) {
    ar_float scaleX;     // offset 0
    ar_float scaleY;     // offset 4
    ar_float translateX; // offset 8
    ar_float translateY; // offset 12
    ar_uint flags;       // offset 16
    ar_uint textureSlot; // offset 20
    ar_uint samplerSlot; // offset 24
    ar_uint pad0;        // offset 28
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderOverlayPushParams>,
    "RenderOverlayPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderOverlayPushParams) == 32u, "RenderOverlayPushParams size must be 32 bytes");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderOverlayPushParams) <= kMaxPushConstantsBytes,
    "RenderOverlayPushParams exceeds 128B budget");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderOverlayPushParams, scaleX) == 0u, "RenderOverlayPushParams::scaleX offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderOverlayPushParams, flags) == 16u, "RenderOverlayPushParams::flags offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderOverlayPushParams, samplerSlot) == 24u,
    "RenderOverlayPushParams::samplerSlot offset");
#endif

AR_GPU_PUSH_STRUCT(RenderMipPushParams) {
    ar_uint sourceSlot;
    ar_uint destinationWidth;
    ar_uint destinationHeight;
    ar_uint pad0;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderMipPushParams) == 16u, "RenderMipPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderMipPushParams, destinationWidth) == 4u, "RenderMipPushParams width offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_OUTPUT_PARAMS_H
