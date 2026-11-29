#version 450
#include "common/bindless_access.glsl"
#include "shared/MaterialGpu.h"
#include "shared/PushConstants.h"
layout(location=0) in vec2 uv;
layout(location=1) in vec3 viewNormal;
layout(location=2) flat in uint materialIndex;
layout(location=3) in vec4 viewTangentAndSign;
layout(location=0) out vec4 gBaseColor;
layout(location=1) out vec4 gNormal;
layout(location=2) out vec2 gMaterial;
layout(location=3) out vec4 gEmissiveAo;
layout(set=0,binding=2,std430) readonly buffer Materials { MaterialGpu values[]; } materialBuffers[];
layout(push_constant) uniform Push { RenderGeometryPushParams params; } pc;
void main() {
    vec3 shadingNormal=normalize(viewNormal);
    vec3 emissive=vec3(0.0);
    float ao=1.0;
    MaterialGpu material = materialBuffers[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    uint flags = material.flagsAndMeta.x;
    vec2 sampleUv = uv * material.uvScaleOffset.xy + material.uvScaleOffset.zw;
    // BaseColor and Emissive views use hardware VK_FORMAT_R8G8B8A8_SRGB so texture() returns linear RGB.
    vec4 baseTex = texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots0.x)], gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]), sampleUv);
    vec4 mrTex = texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots0.y)], gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]), sampleUv);
    vec4 baseFactor = material.baseColorFactor;
    vec2 dataFactor = material.metallicRoughnessAoCutoff.xy;

    if ((flags & 8u) != 0u && !gl_FrontFacing) {
        shadingNormal = -shadingNormal;
    }
    if ((flags & 1u) != 0u) {
        vec3 tangent = viewTangentAndSign.xyz - shadingNormal * dot(shadingNormal, viewTangentAndSign.xyz);
        float tangentLenSq = dot(tangent, tangent);
        if (tangentLenSq > 1e-8) {
            tangent *= inversesqrt(tangentLenSq);
            vec3 bitangent = cross(shadingNormal, tangent) * viewTangentAndSign.w;
            vec3 mapNormal = texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots0.z)], gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]), sampleUv).xyz * 2.0 - 1.0;
            mapNormal.xy *= material.emissiveFactorAndNormalScale.w;
            float mapLenSq = dot(mapNormal, mapNormal);
            if (mapLenSq > 1e-8) {
                mapNormal *= inversesqrt(mapLenSq);
                shadingNormal = normalize(tangent * mapNormal.x + bitangent * mapNormal.y + shadingNormal * mapNormal.z);
            }
        }
    }

    emissive = material.emissiveFactorAndNormalScale.xyz;
    if ((flags & 2u) != 0u) {
        emissive *= texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots0.w)], gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]), sampleUv).rgb;
    }
    if ((flags & 4u) != 0u) {
        float occ = texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots1.x)], gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]), sampleUv).r;
        ao = mix(1.0, occ, clamp(material.metallicRoughnessAoCutoff.z, 0.0, 1.0));
    }
    vec4 linear = baseTex * baseFactor;
    vec2 materialOut = mrTex.bg * dataFactor;
    gBaseColor=linear;
    gNormal=vec4(shadingNormal,0.0);
    gMaterial=materialOut;
    gEmissiveAo=vec4(min(max(emissive,vec3(0.0)),vec3(65504.0)),ao);
}
