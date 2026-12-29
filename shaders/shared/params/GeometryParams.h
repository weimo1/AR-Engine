#ifndef AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// GPU frustum culling compute push parameters (32 bytes).
// Consumed by shaders/geometry/render_scene_cull.comp (GpuCullPass).
AR_GPU_PUSH_STRUCT(RenderCullPushParams) {
    ar_uint instancesSlot; // [system] InstanceGpu[] SSBO slot
    ar_uint frameSlot;     // [system] FrameGpu SSBO slot (viewProj)
    ar_uint commandsSlot;  // [system] SceneDrawCommand[] output SSBO slot
    ar_uint countsSlot;    // [system] CullCounts RW SSBO slot ([0]=visible, [1]=emitted @ +4B)
    ar_uint instanceCount; // [author] Number of candidate instances to test
    ar_uint
        capacity; // [author] Logical command capacity (excess visible instances are counted only)
    ar_uint pad0; // [system] Padding
    ar_uint pad1; // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderCullPushParams) == 32u, "RenderCullPushParams size");
#endif

// Opaque GBuffer geometry pass push parameters (16 bytes).
// Consumed by shaders/geometry/gbuffer.glsl (GBufferPass).
AR_GPU_PUSH_STRUCT(RenderGeometryPushParams) {
    ar_uint instancesSlot; // [system] InstanceGpu[] SSBO slot
    ar_uint materialsSlot; // [system] MaterialGpu[] SSBO slot
    ar_uint frameSlot;     // [system] FrameGpu SSBO slot
    ar_uint samplerSlot;   // [system] Shared linear wrap/aniso material sampler slot
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderGeometryPushParams) == 16u, "RenderGeometryPushParams size");
#endif

// Opaque GBuffer geometry pass with motion-vector MRT push parameters (32 bytes).
// Consumed by shaders/geometry/gbuffer.glsl (GBUFFER_MOTION variants).
AR_GPU_PUSH_STRUCT(RenderGeometryMotionPushParams) {
    ar_uint instancesSlot;      // [system] InstanceGpu[] SSBO slot
    ar_uint materialsSlot;      // [system] MaterialGpu[] SSBO slot
    ar_uint frameSlot;          // [system] FrameGpu SSBO slot (jittered camera)
    ar_uint samplerSlot;        // [system] Shared linear wrap/aniso material sampler slot
    ar_uint temporalViewSlot;   // [system] TemporalViewGpu SSBO slot
    ar_uint prevTransformsSlot; // [system] InstancePrevTransformGpu[] SSBO slot
    ar_uint pad0;               // [system] Padding
    ar_uint pad1;               // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderGeometryMotionPushParams) == 32u, "RenderGeometryMotionPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderGeometryMotionPushParams, temporalViewSlot) == 16u,
    "RenderGeometryMotionPushParams temporalViewSlot offset");
#endif

// HZB build & query flag bits.
#if defined(__cplusplus)
inline constexpr ar_uint kHzbBuildFlagClosest = 1u << 0u;
inline constexpr ar_uint kHzbQueryFlagFlippedYViewport = 1u << 0u;
inline constexpr ar_uint kHzbQueryFlagWriteDiag = 1u << 1u;
inline constexpr ar_uint kHzbTwoPassFlagHasValidHistory = 1u << 2u;
#else
const uint kHzbBuildFlagClosest = 1u << 0u;
const uint kHzbQueryFlagFlippedYViewport = 1u << 0u;
const uint kHzbQueryFlagWriteDiag = 1u << 1u;
const uint kHzbTwoPassFlagHasValidHistory = 1u << 2u;
#endif

// T139 HZB Mip 0 copy compute push parameters (32 bytes).
// Consumed by shaders/geometry/hzb.glsl (render_hzb_copy.comp).
AR_GPU_PUSH_STRUCT(RenderHzbCopyPushParams) {
    ar_uint depthSlot; // [system] Main Reverse-Z D32 depth sampled slot
    ar_uint dstSlot;   // [system] R32Float storage image slot (Mip 0)
    ar_uint width;     // [author] Mip 0 width in texels
    ar_uint height;    // [author] Mip 0 height in texels
    ar_uint modeFlags; // [author] 0 = Furthest, kHzbBuildFlagClosest = Closest
    ar_uint pad0;      // [system] Padding
    ar_uint pad1;      // [system] Padding
    ar_uint pad2;      // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderHzbCopyPushParams) == 32u, "RenderHzbCopyPushParams size");
#endif

// T139 HZB Mip i-1 -> Mip i reduction compute push parameters (32 bytes).
// Consumed by shaders/geometry/hzb.glsl (render_hzb_reduce.comp).
AR_GPU_PUSH_STRUCT(RenderHzbReducePushParams) {
    ar_uint srcSlot;   // [system] Previous mip R32Float sampled slot (single mip view)
    ar_uint dstSlot;   // [system] Current mip R32Float storage image slot (single mip view)
    ar_uint srcWidth;  // [author] Source mip width
    ar_uint srcHeight; // [author] Source mip height
    ar_uint dstWidth;  // [author] Destination mip width
    ar_uint dstHeight; // [author] Destination mip height
    ar_uint modeFlags; // [author] 0 = Furthest (min), kHzbBuildFlagClosest = Closest (max)
    ar_uint pad0;      // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderHzbReducePushParams) == 32u, "RenderHzbReducePushParams size");
#endif

// T140 conservative HZB occlusion diagnostic query compute push parameters (48 bytes).
// Consumed by shaders/geometry/render_hzb_occlusion_query.comp (HzbPass).
AR_GPU_PUSH_STRUCT(RenderHzbQueryPushParams) {
    ar_uint instancesSlot;   // [system] InstanceGpu[] SSBO slot
    ar_uint frameSlot;       // [system] FrameGpu SSBO slot (exact raster jittered viewProj)
    ar_uint hzbSlot;         // [system] Full Furthest HZB R32Float mip chain sampled slot
    ar_uint resultsSlot;     // [system] HzbOcclusionResultGpu[] WO SSBO slot
    ar_uint summarySlot;     // [system] HzbOcclusionSummaryGpu RW SSBO slot
    ar_uint instanceCount;   // [author] Candidate instance count
    ar_uint fullWidth;       // [author] Full render width (Mip 0)
    ar_uint fullHeight;      // [author] Full render height (Mip 0)
    ar_uint mipCount;        // [author] Number of mip levels in Furthest HZB
    ar_uint rectGuardPixels; // [author] Conservative pixel guard band around projected rect
    ar_float depthBias;      // [author] Non-negative conservative device-depth bias
    ar_uint flags;           // [author] kHzbQueryFlagFlippedYViewport
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderHzbQueryPushParams) == 48u, "RenderHzbQueryPushParams size");
#endif

// T141 current-frame frustum + conservative HZB occlusion cull push parameters (64 bytes).
// Consumed by shaders/geometry/render_hzb_cull.comp (HzbPass).
AR_GPU_PUSH_STRUCT(RenderHzbCullPushParams) {
    ar_uint instancesSlot;   // [system] InstanceGpu[] RO SSBO slot
    ar_uint cullFrameSlot;   // [system] Conservative unjittered frustum FrameGpu RO SSBO slot
    ar_uint rasterFrameSlot; // [system] Exact raster (jittered) FrameGpu RO SSBO slot
    ar_uint hzbSlot;         // [system] Full Furthest HZB R32Float mip chain sampled slot
    ar_uint commandsSlot;    // [system] SceneDrawCommand[] WO SSBO slot
    ar_uint countsSlot;      // [system] CullCounts RW SSBO slot ([0]=visible, [1]=emitted @ +4B)
    ar_uint statsSlot;       // [system] HzbCullStatsGpu RW SSBO slot
    ar_uint diagResultsSlot; // [system] Optional HzbOcclusionResultGpu[] WO SSBO slot
    ar_uint instanceCount;   // [author] Total candidate instance count
    ar_uint capacity;        // [author] Logical indirect command capacity
    ar_uint fullWidth;       // [author] Full render width (Mip 0)
    ar_uint fullHeight;      // [author] Full render height (Mip 0)
    ar_uint mipCount;        // [author] Number of mip levels in Furthest HZB
    ar_uint rectGuardPixels; // [author] Conservative pixel guard band around projected rect
    ar_float depthBias;      // [author] Non-negative conservative device-depth bias
    ar_uint flags;           // [author] kHzbQueryFlagFlippedYViewport | kHzbQueryFlagWriteDiag
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderHzbCullPushParams) == 64u, "RenderHzbCullPushParams size");
#endif

// T142 Stage 1 two-pass main vs retest classification push parameters (48 bytes).
// Consumed by shaders/geometry/render_hzb_twopass_classify.comp (HzbPass).
AR_GPU_PUSH_STRUCT(RenderHzbTwoPassClassifyPushParams) {
    ar_uint instancesSlot;       // [system] InstanceGpu[] RO SSBO slot
    ar_uint cullFrameSlot;       // [system] Conservative unjittered frustum FrameGpu RO SSBO slot
    ar_uint prevSlotMapSlot;     // [system] uint[] stable objectId -> previous index (or ForceMain)
    ar_uint prevVisibilitySlot;  // [system] uint[] previous frame visibility mask RO SSBO slot
    ar_uint mainCommandsSlot;    // [system] SceneDrawCommand[] WO SSBO slot (Main batch)
    ar_uint mainCountsSlot;      // [system] CullCounts RW SSBO slot (Main batch)
    ar_uint curVisibilitySlot;   // [system] uint[] current frame state (0=Culled, 1=Main, 2=Retest)
    ar_uint statsSlot;           // [system] HzbCullStatsGpu RW SSBO slot
    ar_uint diagResultsSlot;     // [system] Optional HzbOcclusionResultGpu[] WO SSBO slot
    ar_uint instanceCount;       // [author] Total candidate instance count
    ar_uint capacity;            // [author] Logical indirect command capacity
    ar_uint prevVisibilityCount; // [author] Element count of prevVisibilitySlot
    ar_uint flags;               // [author] kHzbTwoPassFlagHasValidHistory | kHzbQueryFlagWriteDiag
    ar_uint pad0;                // [system] Padding
    ar_uint pad1;                // [system] Padding
    ar_uint pad2;                // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderHzbTwoPassClassifyPushParams) == 64u, "RenderHzbTwoPassClassifyPushParams size");
#endif

// T142 Stage 3 two-pass post-retest & history visibility update push parameters (64 bytes).
// Consumed by shaders/geometry/render_hzb_twopass_retest.comp (HzbPass).
AR_GPU_PUSH_STRUCT(RenderHzbTwoPassRetestPushParams) {
    ar_uint instancesSlot;     // [system] InstanceGpu[] RO SSBO slot
    ar_uint rasterFrameSlot;   // [system] Exact raster (jittered) FrameGpu RO SSBO slot
    ar_uint hzbSlot;           // [system] Current frame Furthest HZB R32Float mip chain sampled slot
    ar_uint finalCommandsSlot; // [system] SceneDrawCommand[] RW SSBO slot (appends after main batch)
    ar_uint finalCountsSlot;   // [system] CullCounts RW SSBO slot (increments without clearing)
    ar_uint curVisibilitySlot; // [system] uint[] RW state (1=Main/2=Retest -> final 0/1 history)
    ar_uint statsSlot;         // [system] HzbCullStatsGpu RW SSBO slot
    ar_uint diagResultsSlot;   // [system] Optional HzbOcclusionResultGpu[] WO SSBO slot
    ar_uint instanceCount;     // [author] Total candidate instance count
    ar_uint capacity;          // [author] Logical indirect command capacity
    ar_uint fullWidth;         // [author] Full render width (Mip 0)
    ar_uint fullHeight;        // [author] Full render height (Mip 0)
    ar_uint mipCount;          // [author] Number of mip levels in Furthest HZB
    ar_uint rectGuardPixels;   // [author] Conservative pixel guard band around projected rect
    ar_float depthBias;        // [author] Non-negative conservative device-depth bias
    ar_uint flags;             // [author] kHzbQueryFlagFlippedYViewport | kHzbQueryFlagWriteDiag
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderHzbTwoPassRetestPushParams) == 64u, "RenderHzbTwoPassRetestPushParams size");
#endif

// T143 HZB & Occlusion diagnostic visualization push parameters (48 bytes).
// Consumed by shaders/geometry/render_hzb_debug_vis.comp (HzbPass).
AR_GPU_PUSH_STRUCT(RenderHzbDebugVisPushParams) {
    ar_uint hzbSlot;           // [system] Furthest or Closest HZB R32Float mip chain sampled slot
    ar_uint diagResultsSlot;   // [system] Optional HzbOcclusionResultGpu[] RO SSBO slot
    ar_uint outDebugSlot;      // [system] RGBA16F storage image output slot
    ar_uint outputWidth;       // [author] Output width in pixels
    ar_uint outputHeight;      // [author] Output height in pixels
    ar_uint mipLevel;          // [author] Selected mip level for mip visualization
    ar_uint mipCount;          // [author] Total mip levels in HZB chain
    ar_uint debugMode;         // [author] 1=FurthestMip, 2=ClosestMip, 3=QueryStatus, 4=SelectedMipHeatmap
    ar_uint instanceCount;     // [author] Number of diagnostic instances in diagResultsSlot
    ar_uint inspectedInstance; // [author] Highlighted instance index (0xFFFFFFFF = none)
    ar_uint pad0;              // [system] Padding
    ar_uint pad1;              // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    sizeof(RenderHzbDebugVisPushParams) == 48u, "RenderHzbDebugVisPushParams size");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H
