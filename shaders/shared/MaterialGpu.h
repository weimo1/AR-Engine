// Single-source 128-byte PBR material & Bindless texture slot DTO (std430).
#ifndef AR_SHADERS_SHARED_MATERIAL_GPU_H
#define AR_SHADERS_SHARED_MATERIAL_GPU_H

#include "SharedPrelude.h"

AR_SHARED_NAMESPACE_BEGIN

AR_GPU_CONST(ar_uint, kAlphaModeOpaque, 0u);
AR_GPU_CONST(ar_uint, kAlphaModeMask, 1u);
AR_GPU_CONST(ar_uint, kAlphaModeBlend, 2u);

AR_GPU_STRUCT(MaterialGpu) {
    ar_vec4 baseColorFactor;              // offset 0
    ar_vec4 emissiveFactorAndNormalScale; // offset 16 (xyz = linear emissive, w = normalScale)
    ar_vec4 metallicRoughnessAoCutoff;    // offset 32 (x = metallic, y = roughness, z = ao, w = alphaCutoff)
    ar_vec4 uvScaleOffset;                // offset 48 (xy = scale, zw = offset)
    ar_uvec4 textureSlots0;               // offset 64 (x = baseColor, y = metalRough, z = normal, w = emissive)
    ar_uvec4 textureSlots1;               // offset 80 (x = occlusion, y = samplerSlot, zw = 0)
    ar_uvec4 flagsAndMeta;                // offset 96 (x = flags, y = alphaMode, z = materialId, w = 0)
    ar_uvec4 reserved;                    // offset 112 (zero)
};

#if defined(__cplusplus)
AR_GPU_STATIC_ASSERT(std::is_trivially_copyable_v<MaterialGpu>, "MaterialGpu must be trivially copyable");
AR_GPU_STATIC_ASSERT(sizeof(MaterialGpu) == 128u, "MaterialGpu size must be 128 bytes");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, baseColorFactor) == 0u, "MaterialGpu::baseColorFactor offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, emissiveFactorAndNormalScale) == 16u, "MaterialGpu::emissiveFactorAndNormalScale offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, metallicRoughnessAoCutoff) == 32u, "MaterialGpu::metallicRoughnessAoCutoff offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, uvScaleOffset) == 48u, "MaterialGpu::uvScaleOffset offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, textureSlots0) == 64u, "MaterialGpu::textureSlots0 offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, textureSlots1) == 80u, "MaterialGpu::textureSlots1 offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, flagsAndMeta) == 96u, "MaterialGpu::flagsAndMeta offset mismatch");
AR_GPU_STATIC_ASSERT(offsetof(MaterialGpu, reserved) == 112u, "MaterialGpu::reserved offset mismatch");
#endif

AR_SHARED_NAMESPACE_END

#endif // AR_SHADERS_SHARED_MATERIAL_GPU_H
