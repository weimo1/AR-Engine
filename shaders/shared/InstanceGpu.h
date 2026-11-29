// Single-source GPU-Driven instance transform & indirect draw metadata DTO (std430, 160 bytes).
#ifndef AR_SHADERS_SHARED_INSTANCE_GPU_H
#define AR_SHADERS_SHARED_INSTANCE_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_STRUCT(InstanceGpu) {
    ar_mat4 modelMatrix;   // offset 0
    ar_vec4 normalColumn0; // offset 64
    ar_vec4 normalColumn1; // offset 80
    ar_vec4 normalColumn2; // offset 96
    ar_vec4 boundsMin;     // offset 112
    ar_vec4 boundsMax;     // offset 128
    ar_uint firstIndex;    // offset 144
    ar_uint indexCount;    // offset 148
    ar_int vertexOffset;   // offset 152
    ar_uint materialIndex; // offset 156
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(std::is_trivially_copyable_v<InstanceGpu>, "InstanceGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(InstanceGpu) == 160u, "InstanceGpu size must be 160 bytes");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, modelMatrix) == 0u, "InstanceGpu::modelMatrix offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, normalColumn0) == 64u, "InstanceGpu::normalColumn0 offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, normalColumn1) == 80u, "InstanceGpu::normalColumn1 offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, normalColumn2) == 96u, "InstanceGpu::normalColumn2 offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, boundsMin) == 112u, "InstanceGpu::boundsMin offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, boundsMax) == 128u, "InstanceGpu::boundsMax offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, firstIndex) == 144u, "InstanceGpu::firstIndex offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, indexCount) == 148u, "InstanceGpu::indexCount offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, vertexOffset) == 152u, "InstanceGpu::vertexOffset offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(InstanceGpu, materialIndex) == 156u, "InstanceGpu::materialIndex offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_INSTANCE_GPU_H
