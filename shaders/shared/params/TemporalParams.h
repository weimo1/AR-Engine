#ifndef AR_SHADERS_SHARED_PARAMS_TEMPORAL_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_TEMPORAL_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// TemporalHistoryExportPass.cpp / ExportHistoryDepth -> ViewHistory.RefDepth (R32Float, 0 = sky)
// Independent from GTAO so temporal history depth preparation has zero coupling to GTAO shaders.
AR_GPU_PUSH_STRUCT(RenderTemporalHistoryDepthPushParams) {
    ar_uint depthSlot;    // Main Reverse-Z D32 scene depth texture
    ar_uint frameSlot;    // FrameGpu storage buffer (view, invViewProj)
    ar_uint outputWidth;  // Target history width in pixels
    ar_uint outputHeight; // Target history height in pixels
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderTemporalHistoryDepthPushParams) == 16u,
    "RenderTemporalHistoryDepthPushParams size");
#endif

// TaaPass.cpp / TaaResolve (8x8 Compute) -> NextHistoryHdr (RGBA16F) + NextHistoryDepth (R32F)
// Optional outDebugSlot (RGBA16F) receives diagnostic visualizations without polluting history.
// modeFlags bit layout:
//   bits  0..2 : clipMode (0=None, 1=RgbClamp, 2=YcocgClamp, 3=YcocgAabbClip, 4=VarianceClip)
//   bits  3..4 : velocityDilation (0=Center, 1=Cross5, 2=Box3x3)
//   bit   5    : historyFilter (0=Bilinear, 1=CatmullRom5Tap)
//   bit   6    : currentFilter (0=Bilinear, 1=BlackmanHarris3x3)
//   bit   7    : adaptiveWeight (0=fixed baseHistoryWeight, 1=adaptive)
//   bit   8    : karisWeighting (0=off, 1=on)
//   bit   9    : skyRotationReprojection (0=off, 1=on)
//   bit   10   : depthDisocclusion (0=off, 1=on)
//   bit   11   : hasHistory (1=prevHdrSlot & prevDepthSlot are valid committed history)
//   bit   12   : reactiveIsRevealage (0=R8 coverage, 1=R16F OIT revealage -> reactive=1-r)
//   bits 16..20: debugView (0=None, 1..14=TaaDebugView)
AR_GPU_PUSH_STRUCT(RenderTaaResolvePushParams) {
    ar_uint currentHdrSlot;       // Current jittered linear HDR scene color (RGBA16F)
    ar_uint currentDepthSlot;     // Current Reverse-Z D32 scene depth
    ar_uint motionSlot;           // GBuffer 5th attachment RGBA16F (motionUV, prevViewZ, validCode)
    ar_uint prevHdrSlot;          // Previous committed fixed-grid HDR history (0 if unavailable)
    ar_uint prevDepthSlot;        // Previous committed fixed-grid linear depth (0 if unavailable)
    ar_uint reactiveSlot;         // Optional transparency reactive / OIT revealage (0 if none)
    ar_uint frameSlot;            // Current FrameGpu buffer
    ar_uint temporalViewSlot;     // Current TemporalViewGpu buffer
    ar_uint linearSamplerSlot;    // LinearClamp sampler
    ar_uint outHdrSlot;           // Output NextHistoryHdr (RGBA16F StorageImage)
    ar_uint outDepthSlot;         // Output NextHistoryDepth (R32Float StorageImage)
    ar_uint outDebugSlot;         // Optional diagnostic RGBA16F StorageImage (0 if debugView==0)
    ar_uint outputWidth;          // Native render width in pixels
    ar_uint outputHeight;         // Native render height in pixels
    ar_uint modeFlags;            // Packed algorithm/feature/debug flags
    ar_uint historyAge;           // Committed history age before this frame (0 on first/reset)
    ar_float baseHistoryWeight;   // Target history blend weight h in [0, 0.98]
    ar_float minHistoryWeight;    // Lower bound for adaptive history weight
    ar_float varianceGamma;       // Variance clipping gamma (default 1.25)
    ar_float depthAbsTolerance;   // Disocclusion absolute depth tolerance (meters)
    ar_float depthRelTolerance;   // Disocclusion relative depth tolerance (fraction of expected Z)
    ar_float velocityRejectScale; // Adaptive velocity rejection scale
    ar_float reactiveStrength;    // Adaptive transparency reactive attenuation [0, 1]
    ar_float pad0;                // 16-byte alignment padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderTaaResolvePushParams) == 96u, "RenderTaaResolvePushParams must be 96 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderTaaResolvePushParams, baseHistoryWeight) == 64u,
    "RenderTaaResolvePushParams::baseHistoryWeight offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_TEMPORAL_PARAMS_H
