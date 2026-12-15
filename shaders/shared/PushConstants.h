// Single-source typed PushConstant parameter structs (all strictly <= kMaxPushConstantsBytes =
// 128B).
#ifndef AR_SHADERS_SHARED_PUSH_CONSTANTS_H
#define AR_SHADERS_SHARED_PUSH_CONSTANTS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Display / tone-mapping pass push parameters (32 bytes).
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
    std::is_trivially_copyable_v<DisplayPushParams>,
    "DisplayPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(DisplayPushParams) == 32u, "DisplayPushParams size must be 32 bytes");
AR_GPU_STATIC_ASSERT(
    sizeof(DisplayPushParams) <= kMaxPushConstantsBytes, "DisplayPushParams exceeds 128B budget");
AR_GPU_STATIC_ASSERT(
    offsetof(DisplayPushParams, hdrImageSlot) == 0u, "DisplayPushParams::hdrImageSlot offset");
AR_GPU_STATIC_ASSERT(
    offsetof(DisplayPushParams, exposureScale) == 16u, "DisplayPushParams::exposureScale offset");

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

AR_GPU_PUSH_STRUCT(RenderCullPushParams) {
    ar_uint instancesSlot;
    ar_uint frameSlot;
    ar_uint commandsSlot;
    ar_uint countsSlot;
    ar_uint instanceCount;
    ar_uint capacity;
    ar_uint pad0;
    ar_uint pad1;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderCullPushParams) == 32u, "RenderCullPushParams size");
#endif

AR_GPU_PUSH_STRUCT(RenderGeometryPushParams) {
    ar_uint instancesSlot;
    ar_uint materialsSlot;
    ar_uint frameSlot;
    ar_uint samplerSlot;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderGeometryPushParams) == 16u, "RenderGeometryPushParams size");
#endif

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

AR_GPU_PUSH_STRUCT(RenderSkyboxPushParams) {
    ar_uint depthSlot;
    ar_uint environmentSlot;
    ar_uint frameSlot;
    ar_uint samplerSlot;
    ar_float intensity;
    ar_float rotationRadians;
    ar_uint pad0;
    ar_uint pad1;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderSkyboxPushParams) == 32u, "RenderSkyboxPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderSkyboxPushParams, intensity) == 16u, "RenderSkyboxPushParams float offset");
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

// Production HDR multi-mip Bloom push parameters (32 bytes):
// mode 0 = prefilter+downsample (soft threshold), 1 = 13-tap downsample, 2 = 3x3 tent upsample.
AR_GPU_PUSH_STRUCT(RenderBloomPushParams) {
    ar_uint sourceSlot;
    ar_uint samplerSlot;
    ar_uint dstWidth;
    ar_uint dstHeight;
    ar_uint mode;
    ar_float threshold;
    ar_float knee;
    ar_float filterRadius;
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderBloomPushParams) == 32u, "RenderBloomPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderBloomPushParams, mode) == 16u, "RenderBloomPushParams mode offset");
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
    ar_uint pad0;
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

// Production RenderGraph Forward Transparent & OIT Accumulation push parameters (80 bytes).
AR_GPU_PUSH_STRUCT(RenderTransparentPushParams) {
    ar_uint instancesSlot;        // offset 0
    ar_uint materialsSlot;        // offset 4
    ar_uint frameSlot;            // offset 8
    ar_uint lightSlot;            // offset 12
    ar_uint localLightsSlot;      // offset 16
    ar_uint shadowSlot;           // offset 20
    ar_uint irradianceSlot;       // offset 24
    ar_uint specularSlot;         // offset 28
    ar_uint brdfSlot;             // offset 32
    ar_uint materialSampler;      // offset 36
    ar_uint linearSampler;        // offset 40
    ar_uint shadowSampler;        // offset 44
    ar_uint flags;                // offset 48 (bit0 = shadows, bit1 = IBL)
    ar_uint localLightCount;      // offset 52
    ar_float depthBias;           // offset 56
    ar_float pcfRadius;           // offset 60
    ar_float environmentRotation; // offset 64
    ar_float pad0;                // offset 68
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

// Production Ground Truth Ambient Occlusion (GTAO) main pass push parameters (48 bytes).
AR_GPU_PUSH_STRUCT(RenderGtaoPushParams) {
    ar_uint depthSlot;      // offset 0
    ar_uint normalSlot;     // offset 4
    ar_uint frameSlot;      // offset 8
    ar_uint outputWidth;    // offset 12
    ar_uint outputHeight;   // offset 16
    ar_float radiusMeters;  // offset 20
    ar_float strength;      // offset 24
    ar_float falloff;       // offset 28
    ar_uint pad0;           // offset 32
    ar_uint pad1;           // offset 36
    ar_uint pad2;           // offset 40
    ar_uint pad3;           // offset 44
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoPushParams>,
    "RenderGtaoPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoPushParams) == 48u, "RenderGtaoPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoPushParams, radiusMeters) == 20u, "RenderGtaoPushParams radiusMeters offset");
#endif

// Production GTAO edge-preserving bilateral blur pass push parameters (32 bytes).
AR_GPU_PUSH_STRUCT(RenderGtaoBlurPushParams) {
    ar_uint rawAoSlot;      // offset 0
    ar_uint depthSlot;      // offset 4
    ar_uint normalSlot;     // offset 8
    ar_uint frameSlot;      // offset 12
    ar_uint outputWidth;    // offset 16
    ar_uint outputHeight;   // offset 20
    ar_uint pad0;           // offset 24
    ar_uint pad1;           // offset 28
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

#endif // AR_SHADERS_SHARED_PUSH_CONSTANTS_H
