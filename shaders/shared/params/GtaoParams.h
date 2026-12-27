// Shared CPU/GLSL push constant parameters for GTAO (depth prefilter, spatial evaluate, bilateral
// blur). All layout offsets and sizes are validated at build time by ar_shader_reflect.
#ifndef AR_SHADERS_SHARED_PARAMS_GTAO_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_GTAO_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// GTAO view-space depth pyramid prefilter parameters (32 bytes).
// Consumed by shaders/lighting/render_gtao_depth.frag (GtaoDepthPass).
AR_GPU_PUSH_STRUCT(RenderGtaoDepthPushParams) {
    ar_uint
        sourceSlot;    // [system] Mip 0: Reverse-Z D32 depth; Mip > 0: previous R32F view-depth mip
    ar_uint frameSlot; // [system] Mip 0 only: FrameGpu SSBO slot (view, invViewProj)
    ar_uint outputWidth;   // [system] Target mip render-area width in pixels (>= 1)
    ar_uint outputHeight;  // [system] Target mip render-area height in pixels (>= 1)
    ar_float radiusMeters; // [author] AO sampling radius in view-space meters (> 0)
    ar_float falloff;      // [author] Far-surface fade start ratio in [0, 1]
    ar_uint level;         // [author] Target mip level (0 = linearize depth, >= 1 = downsample)
    ar_uint pad;           // [system] 16-byte alignment padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoDepthPushParams>,
    "RenderGtaoDepthPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoDepthPushParams) == 32u, "GTAO depth parameters");
#endif

// Single-dispatch GTAO view-space depth pyramid prefilter parameters (48 bytes).
// Consumed by shaders/lighting/render_gtao_depth.comp (GtaoDepthPass Compute backend).
AR_GPU_PUSH_STRUCT(RenderGtaoDepthComputePushParams) {
    ar_uint depthSlot;     // [system] offset 0:  Main Reverse-Z D32 depth texture (Mip 0)
    ar_uint frameSlot;     // [system] offset 4:  FrameGpu SSBO slot (view, invViewProj)
    ar_uint outMip0Slot;   // [system] offset 8:  R32F storage image view for Mip 0 (required)
    ar_uint outMip1Slot;   // [system] offset 12: R32F storage image view for Mip 1 (optional)
    ar_uint outMip2Slot;   // [system] offset 16: R32F storage image view for Mip 2 (optional)
    ar_uint outMip3Slot;   // [system] offset 20: R32F storage image view for Mip 3 (optional)
    ar_uint outMip4Slot;   // [system] offset 24: R32F storage image view for Mip 4 (optional)
    ar_uint levelCount;    // [author] offset 28: Valid mip levels in [1, 5]
    ar_uint fullWidth;     // [system] offset 32: Mip 0 width in pixels (>= 1)
    ar_uint fullHeight;    // [system] offset 36: Mip 0 height in pixels (>= 1)
    ar_float radiusMeters; // [author] offset 40: AO sampling radius in view-space meters (> 0)
    ar_float falloff;      // [author] offset 44: Far-surface fade start ratio in [0, 1]
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoDepthComputePushParams>,
    "RenderGtaoDepthComputePushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderGtaoDepthComputePushParams) == 48u, "GTAO compute depth parameters");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoDepthComputePushParams, radiusMeters) == 40u,
    "GTAO compute depth radiusMeters offset");
#endif

// Spatial Ground Truth Ambient Occlusion (GTAO) evaluation push parameters (80 bytes).
// Consumed by shaders/lighting/render_gtao.frag (Fragment) and render_gtao_eval.comp (Compute).
AR_GPU_PUSH_STRUCT(RenderGtaoPushParams) {
    ar_uint depthSlot;     // [system] offset 0:  Main Reverse-Z D32 depth texture
    ar_uint normalSlot;    // [system] offset 4:  View-space normal texture (RGBA16F)
    ar_uint frameSlot;     // [system] offset 8:  FrameGpu SSBO slot (view, proj, invViewProj)
    ar_uint outputWidth;   // [system] offset 12: Output width in pixels (>= 1)
    ar_uint outputHeight;  // [system] offset 16: Output height in pixels (>= 1)
    ar_float radiusMeters; // [author] offset 20: World/view-space AO radius in meters (> 0)
    ar_float strength;     // [author] offset 24: Visibility exponent (>= 0)
    ar_float falloff;      // [author] offset 28: Distance falloff start ratio in [0, 1)
    ar_uint sliceCount;    // [author] offset 32: Angular horizon slices per pixel (2..4)
    ar_uint stepsPerSide;  // [author] offset 36: March steps per half-slice (3..4)
    ar_uint
        mipDepthSlot; // [system] offset 40: Optional R32F view-depth pyramid (AR_GTAO_DEPTH_MIPS)
    ar_uint maxDepthMip;    // [author] offset 44: Max valid mip index in mipDepthSlot (levels - 1)
    ar_uint smoothDepthLod; // [author] offset 48: Blend horizon angles near mip boundaries
    ar_uint
        maxScreenRadiusPx; // [author] offset 52: Max screen-space search radius cap (64/128/256 px)
    ar_uint thicknessMode; // [author] offset 56: 0=None, 1=FlowerDecay, 2=XeGtaoCompensation
    ar_float
        thicknessHeuristic; // [author] offset 60: Decay [0,1] (Flower) or Z-scale [0,4] (XeGTAO)
    ar_uint outAoSlot;      // [system] offset 64: Writeonly R8Unorm storage image (Compute backend)
    ar_uint temporalPhase; // [author] offset 68: AO-05 24-phase index (6 rot x 4 radial) in [0, 23]
    ar_uint temporalFlags; // [author] offset 72: bit0=enable 24-phase spatiotemporal IGN jitter
    ar_uint pad2;          // [system] offset 76: 16-byte alignment padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoPushParams>,
    "RenderGtaoPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(RenderGtaoPushParams) == 80u, "RenderGtaoPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoPushParams, radiusMeters) == 20u,
    "RenderGtaoPushParams radiusMeters offset");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoPushParams, outAoSlot) == 64u, "RenderGtaoPushParams outAoSlot offset");
#endif

// GTAO depth- and normal-aware bilateral filter push parameters (32 bytes).
// Consumed by shaders/lighting/render_gtao_blur.frag (Fragment) and render_gtao_blur.comp
// (Compute).
AR_GPU_PUSH_STRUCT(RenderGtaoBlurPushParams) {
    ar_uint rawAoSlot;    // [system] offset 0:  Unfiltered R8 visibility texture from GtaoMain
    ar_uint depthSlot;    // [system] offset 4:  Main Reverse-Z D32 depth texture
    ar_uint normalSlot;   // [system] offset 8:  View-space normal texture (RGBA16F)
    ar_uint frameSlot;    // [system] offset 12: FrameGpu SSBO slot (proj, nearFarAndFlags)
    ar_uint outputWidth;  // [system] offset 16: Output width in pixels (>= 1)
    ar_uint outputHeight; // [system] offset 20: Output height in pixels (>= 1)
    ar_uint outAoSlot;    // [system] offset 24: Writeonly R8Unorm storage image (Compute backend)
    ar_uint pad0;         // [system] offset 28: Padding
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

// Temporal GTAO reprojection and accumulation push parameters (96 bytes, TA-10 / AO-06).
// Consumed by shaders/lighting/render_gtao_temporal.comp (GtaoPass Temporal stage).
AR_GPU_PUSH_STRUCT(RenderGtaoTemporalPushParams) {
    ar_uint currentAoSlot;    // [system] offset 0:  Current spatially filtered R8Unorm AO
    ar_uint currentDepthSlot; // [system] offset 4:  Current Reverse-Z D32 depth
    ar_uint motionSlot;       // [system] offset 8:  GBuffer 5th RGBA16F motion attachment
    ar_uint prevAoSlot;       // [system] offset 12: Previous committed R8Unorm AO history (0=none)
    ar_uint prevDepthSlot;    // [system] offset 16: Shared previous raster-grid R32F linear view depth (0=none)
    ar_uint frameSlot;        // [system] offset 20: FrameGpu SSBO slot
    ar_uint temporalViewSlot; // [system] offset 24: TemporalViewGpu SSBO slot
    ar_uint linearSamplerSlot; // [system] offset 28: LinearClamp sampler slot
    ar_uint outAoSlot;         // [system] offset 32: Output R8Unorm storage image (NextAoHistory)
    ar_uint outRefDepthSlot; // [system] offset 36: Optional R32F shared ref depth write (0 if TAA)
    ar_uint outDebugSlot;    // [system] offset 40: Optional RGBA16F diagnostic storage image
    ar_uint outputWidth;     // [system] offset 44: Output width in pixels (>= 1)
    ar_uint outputHeight;    // [system] offset 48: Output height in pixels (>= 1)
    ar_uint modeFlags;       // [author] offset 52: bit0=hasHist, bit1=adaptive, bits4..7=debug
    ar_uint historyAge;      // [system] offset 56: Consecutive valid AO history frames
    ar_float baseHistoryWeight;   // [author] offset 60: Max steady-state AO history blend [0, 0.96]
    ar_float minHistoryWeight;    // [author] offset 64: Min adaptive AO history blend [0, base]
    ar_float varianceGamma;       // [author] offset 68: 3x3 AO neighborhood variance multiplier
    ar_float depthAbsTolerance;   // [author] offset 72: Absolute view-depth disocclusion tol (m)
    ar_float depthRelTolerance;   // [author] offset 76: Relative view-depth disocclusion tol
    ar_float velocityRejectScale; // [author] offset 80: Pixel-speed rejection decay scale
    ar_uint pad0;                 // [system] offset 84: Padding
    ar_uint pad1;                 // [system] offset 88: Padding
    ar_uint pad2;                 // [system] offset 92: Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<RenderGtaoTemporalPushParams>,
    "RenderGtaoTemporalPushParams must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderGtaoTemporalPushParams) == 96u, "RenderGtaoTemporalPushParams size");
AR_GPU_STATIC_ASSERT(
    sizeof(RenderGtaoTemporalPushParams) <= kMaxPushConstantsBytes,
    "RenderGtaoTemporalPushParams budget");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGtaoTemporalPushParams, baseHistoryWeight) == 60u,
    "RenderGtaoTemporalPushParams baseHistoryWeight offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_GTAO_PARAMS_H
