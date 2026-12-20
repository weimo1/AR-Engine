#version 450
// GBufferPass.cpp / GBuffer -> 4 MRT (BaseColor RGBA8, ViewNormal RGBA16F, Material RG8, EmissiveAo RGBA16F) + Reverse-Z D32 depth
// Variants (shaders.json variant_groups "gbuffer"):
//   - GBUFFER_VERTEX   : PackedStaticVertex + InstanceGpu[] + FrameGpu -> clip pos & view-space normal/tangent
//   - GBUFFER_FRAGMENT : MaterialGpu[] + material textures (samplerSlot) -> 4 GBuffer color attachments + alpha-mask discard
// Vertex outputs (location 0..3) and fragment inputs (location 0..3) stay co-located here.

#if (defined(GBUFFER_VERTEX) + defined(GBUFFER_FRAGMENT)) != 1
#error Select exactly one stage: GBUFFER_VERTEX or GBUFFER_FRAGMENT
#endif

#ifdef GBUFFER_VERTEX
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/FrameGpu.h"
#include "shared/InstanceGpu.h"
#include "shared/params/GeometryParams.h"

layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
} pc;

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec3 normal;
layout(location = 3) in vec4 tangent;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 viewNormal;
layout(location = 2) flat out uint materialIndex;
layout(location = 3) out vec4 viewTangentAndSign;

layout(set = 0, binding = 2, std430) readonly buffer Instances {
    InstanceGpu values[];
} instanceBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

void main() {
    InstanceGpu item =
        instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    gl_Position = frame.viewProj * item.modelMatrix * vec4(position, 1.0);
    outUv = uv;
    mat3 worldNormal =
        mat3(item.normalColumn0.xyz, item.normalColumn1.xyz, item.normalColumn2.xyz);
    viewNormal = mat3(frame.view) * worldNormal * normal;
    float sign = determinant(mat3(item.modelMatrix)) < 0.0 ? -1.0 : 1.0;
    viewTangentAndSign =
        vec4(mat3(frame.view) * mat3(item.modelMatrix) * tangent.xyz, tangent.w * sign);
    materialIndex = item.materialIndex;
}
#endif // GBUFFER_VERTEX

#ifdef GBUFFER_FRAGMENT
#include "common/material_alpha.glsl"
#include "shared/MaterialGpu.h"
#include "shared/params/GeometryParams.h"

layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
} pc;

layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 viewNormal;
layout(location = 2) flat in uint materialIndex;
layout(location = 3) in vec4 viewTangentAndSign;

layout(location = 0) out vec4 gBaseColor;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec2 gMaterial;
layout(location = 3) out vec4 gEmissiveAo;

layout(set = 0, binding = 2, std430) readonly buffer Materials {
    MaterialGpu values[];
} materialBuffers[];

void main() {
    MaterialGpu material =
        materialBuffers[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    vec2 sampleUv = arMaterialSampleUv(material, uv);
    // BaseColor and Emissive views use hardware VK_FORMAT_R8G8B8A8_SRGB so texture() returns linear RGB.
    vec4 linear = arSampleMaterialBaseColor(material, sampleUv, pc.params.samplerSlot);
    if (arShouldDiscardAlphaMask(material, linear.a)) {
        discard;
    }

    vec3 shadingNormal = normalize(viewNormal);
    vec3 emissive = vec3(0.0);
    float ao = 1.0;
    uint flags = material.flagsAndMeta.x;
    vec4 mrTex = arSampleMaterialTexture(material.textureSlots0.y, pc.params.samplerSlot, sampleUv);
    vec2 dataFactor = material.metallicRoughnessAoCutoff.xy;

    if ((flags & 8u) != 0u && !gl_FrontFacing) {
        shadingNormal = -shadingNormal;
    }
    if ((flags & 1u) != 0u) {
        vec3 tangent =
            viewTangentAndSign.xyz - shadingNormal * dot(shadingNormal, viewTangentAndSign.xyz);
        float tangentLenSq = dot(tangent, tangent);
        if (tangentLenSq > 1e-8) {
            tangent *= inversesqrt(tangentLenSq);
            vec3 bitangent = cross(shadingNormal, tangent) * viewTangentAndSign.w;
            vec3 mapNormal =
                arSampleMaterialTexture(material.textureSlots0.z, pc.params.samplerSlot, sampleUv)
                        .xyz *
                    2.0 -
                1.0;
            mapNormal.xy *= material.emissiveFactorAndNormalScale.w;
            float mapLenSq = dot(mapNormal, mapNormal);
            if (mapLenSq > 1e-8) {
                mapNormal *= inversesqrt(mapLenSq);
                shadingNormal = normalize(
                    tangent * mapNormal.x + bitangent * mapNormal.y + shadingNormal * mapNormal.z);
            }
        }
    }

    emissive = material.emissiveFactorAndNormalScale.xyz;
    if ((flags & 2u) != 0u) {
        emissive *=
            arSampleMaterialTexture(material.textureSlots0.w, pc.params.samplerSlot, sampleUv).rgb;
    }
    if ((flags & 4u) != 0u) {
        float occ =
            arSampleMaterialTexture(material.textureSlots1.x, pc.params.samplerSlot, sampleUv).r;
        ao = mix(1.0, occ, clamp(material.metallicRoughnessAoCutoff.z, 0.0, 1.0));
    }
    vec2 materialOut = mrTex.bg * dataFactor;
    gBaseColor = linear;
    gNormal = vec4(shadingNormal, 0.0);
    gMaterial = materialOut;
    gEmissiveAo = vec4(min(max(emissive, vec3(0.0)), vec3(65504.0)), ao);
}
#endif // GBUFFER_FRAGMENT
