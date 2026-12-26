#ifndef AR_SHADERS_SHARED_PARAMS_POSTPROCESS_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_POSTPROCESS_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Production HDR multi-mip Bloom push parameters (32 bytes):
// All three bloom.glsl variants use the same packet. The stage is selected at compile time.
AR_GPU_PUSH_STRUCT(RenderBloomPushParams) {
    ar_uint sourceSlot;
    ar_uint samplerSlot;
    ar_uint dstWidth;
    ar_uint dstHeight;
    ar_uint reserved;      // Keep the original 32-byte layout.
    ar_float threshold;    // Prefilter: brightness cutoff in linear HDR.
    ar_float knee;         // Prefilter: soft transition as a fraction of threshold.
    ar_float filterRadius; // Upsample: tent radius in destination pixels.
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderBloomPushParams) == 32u, "RenderBloomPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderBloomPushParams, threshold) == 20u, "RenderBloomPushParams threshold offset");
#endif

// Production LDR FXAA 3.11 push parameters (32 bytes).
AR_GPU_PUSH_STRUCT(RenderFxaaPushParams) {
    ar_uint sourceSlot;
    ar_uint samplerSlot;
    ar_uint outputWidth;
    ar_uint outputHeight;
    ar_float contrastThreshold;
    ar_float relativeThreshold;
    ar_float subpixelQuality;
    ar_uint inputIsLinear; // 1 = sRGB-format source (hardware-decoded linear), 0 = UNORM sRGB.
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderFxaaPushParams) == 32u, "RenderFxaaPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderFxaaPushParams, contrastThreshold) == 16u,
    "RenderFxaaPushParams contrast offset");
#endif

// Interactive Shader Lab HDR experiment push parameters (48 bytes).
AR_GPU_PUSH_STRUCT(RenderShaderLabPushParams) {
    ar_uint sourceSlot;
    ar_uint samplerSlot;
    ar_uint outputWidth;
    ar_uint outputHeight;
    ar_float p0;
    ar_float p1;
    ar_float p2;
    ar_float p3;
    ar_float p4;
    ar_float p5;
    ar_float p6;
    ar_float p7;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderShaderLabPushParams) == 48u, "RenderShaderLabPushParams size");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderShaderLabPushParams) <= kMaxPushConstantsBytes,
    "RenderShaderLabPushParams budget");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderShaderLabPushParams, p0) == 16u, "RenderShaderLabPushParams p0 offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderShaderLabPushParams, p4) == 32u, "RenderShaderLabPushParams p4 offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_POSTPROCESS_PARAMS_H
