#ifndef AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H
#define AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H

#include "BindlessSlots.h"
#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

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

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_PARAMS_GEOMETRY_PARAMS_H
