// Single-source temporal view & per-instance previous-transform GPU DTOs (std430).
// Kept separate from the frozen 320-byte FrameGpu and 144-byte InstanceGpu so non-temporal
// passes pay zero extra bandwidth or layout churn.
#ifndef AR_SHADERS_SHARED_TEMPORAL_GPU_H
#define AR_SHADERS_SHARED_TEMPORAL_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Per-view temporal camera parameters (320 bytes, 16-byte aligned).
AR_GPU_STRUCT(TemporalViewGpu) {
    ar_mat4 currentUnjitteredViewProj;  // offset 0
    ar_mat4 previousUnjitteredViewProj; // offset 64
    ar_mat4 previousView; // offset 128 (expectedPrevViewDepth = -(previousView * prevWorld).z)
    ar_mat4 skyReproject; // offset 192 (rotation-only NDC -> prev unjittered clip; identity on pure
                          // translation)
    ar_vec4 jitterAndPrevJitterPixels; // offset 256 (xy = curJitterPx, zw = prevJitterPx)
    ar_vec4 renderExtentAndInv;        // offset 272 (xy = W, H; zw = 1/W, 1/H)
    ar_uvec4 temporalFlags; // offset 288 (x = hasPreviousFrame(0/1), y = prevTransformCount,
                            // z = historyAge, w = flags)
    ar_vec4 reserved;       // offset 304
};

// Per-instance previous-frame world transform aligned with compact gl_InstanceIndex (80 bytes).
AR_GPU_STRUCT(InstancePrevTransformGpu) {
    ar_mat4 prevModelMatrix; // offset 0
    ar_uvec4 meta;           // offset 64 (x = valid(0/1), y = reserved, z = reserved, w = reserved)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<TemporalViewGpu>, "TemporalViewGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(TemporalViewGpu) == 320u, "TemporalViewGpu size must be 320 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(TemporalViewGpu, previousUnjitteredViewProj) == 64u,
    "TemporalViewGpu::previousUnjitteredViewProj offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(TemporalViewGpu, previousView) == 128u,
    "TemporalViewGpu::previousView offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(TemporalViewGpu, skyReproject) == 192u,
    "TemporalViewGpu::skyReproject offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(TemporalViewGpu, jitterAndPrevJitterPixels) == 256u,
    "TemporalViewGpu::jitterAndPrevJitterPixels offset mismatch");
AR_GPU_STATIC_ASSERT(
    offsetof(TemporalViewGpu, temporalFlags) == 288u,
    "TemporalViewGpu::temporalFlags offset mismatch");

AR_GPU_STATIC_ASSERT(
    std::is_trivially_copyable_v<InstancePrevTransformGpu>,
    "InstancePrevTransformGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(
    sizeof(InstancePrevTransformGpu) == 80u, "InstancePrevTransformGpu size must be 80 bytes");
AR_GPU_STATIC_ASSERT(
    offsetof(InstancePrevTransformGpu, meta) == 64u,
    "InstancePrevTransformGpu::meta offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_TEMPORAL_GPU_H
