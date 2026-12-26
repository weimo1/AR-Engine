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

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H
