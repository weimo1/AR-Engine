// Single-source Global Bindless Set 0 logical binding indices shared by C++ RHI and GLSL.
#ifndef AR_SHADERS_SHARED_BINDLESS_SLOTS_H
#define AR_SHADERS_SHARED_BINDLESS_SLOTS_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_CONST(ar_uint, kBindlessSet, 0u);
AR_GPU_CONST(ar_uint, kBindingSampledImages, 0u);
AR_GPU_CONST(ar_uint, kBindingStorageImages, 1u);
AR_GPU_CONST(ar_uint, kBindingStorageBuffers, 2u);
AR_GPU_CONST(ar_uint, kBindingUniformBuffers, 3u);
AR_GPU_CONST(ar_uint, kBindingSamplers, 4u);
AR_GPU_CONST(ar_uint, kDefaultBindlessSlot, 0u);
AR_GPU_CONST(ar_uint, kMaxPushConstantsBytes, 128u);

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_BINDLESS_SLOTS_H
