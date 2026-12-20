#ifndef AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

// Background cubemap skybox push parameters (32 bytes).
// Consumed by shaders/atmosphere/render_skybox.frag (SkyboxPass).
AR_GPU_PUSH_STRUCT(RenderSkyboxPushParams) {
    ar_uint depthSlot;        // [system] Main Reverse-Z D32 depth (0.0 = sky background)
    ar_uint environmentSlot;  // [system] Environment HDR Cube texture slot
    ar_uint frameSlot;        // [system] FrameGpu SSBO slot (invViewProj, cameraPosAndTime)
    ar_uint samplerSlot;      // [system] LinearMipClamp sampler slot
    ar_float intensity;       // [author] Radiance multiplier (>= 0)
    ar_float rotationRadians; // [author] World-Y cubemap rotation in radians
    ar_uint pad0;             // [system] Padding
    ar_uint pad1;             // [system] Padding
};
#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(sizeof(RenderSkyboxPushParams) == 32u, "RenderSkyboxPushParams size");
AR_GPU_STATIC_ASSERT(
    offsetof(RenderSkyboxPushParams, intensity) == 16u, "RenderSkyboxPushParams float offset");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H
