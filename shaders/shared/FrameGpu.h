// Single-source per-frame camera/view GPU DTO (std140/std430 identical, 320 bytes).
#ifndef AR_SHADERS_SHARED_FRAME_GPU_H
#define AR_SHADERS_SHARED_FRAME_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_STRUCT(FrameGpu) {
    ar_mat4 view;                  // offset 0
    ar_mat4 proj;                  // offset 64
    ar_mat4 viewProj;              // offset 128
    ar_mat4 invViewProj;           // offset 192
    ar_vec4 cameraPosAndTime;      // offset 256 (xyz = worldPos, w = elapsedSec)
    ar_vec4 viewportAndInvExtent;  // offset 272 (xy = width/height, zw = 1/width, 1/height)
    ar_vec4 nearFarAndFlags;       // offset 288 (x = near, y = far, z = reverseZ(1/0), w = exposureEV)
    ar_uvec4 frameMeta;            // offset 304 (x = frameIndex, y = debugMode, z = flags, w = 0)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(std::is_trivially_copyable_v<FrameGpu>, "FrameGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(FrameGpu) == 320u, "FrameGpu size must be 320 bytes");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, view) == 0u, "FrameGpu::view offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, proj) == 64u, "FrameGpu::proj offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, viewProj) == 128u, "FrameGpu::viewProj offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, invViewProj) == 192u, "FrameGpu::invViewProj offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, cameraPosAndTime) == 256u, "FrameGpu::cameraPosAndTime offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, viewportAndInvExtent) == 272u, "FrameGpu::viewportAndInvExtent offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, nearFarAndFlags) == 288u, "FrameGpu::nearFarAndFlags offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(FrameGpu, frameMeta) == 304u, "FrameGpu::frameMeta offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_FRAME_GPU_H
