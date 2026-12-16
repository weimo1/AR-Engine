#ifndef AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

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

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_ATMOSPHERE_PARAMS_H
