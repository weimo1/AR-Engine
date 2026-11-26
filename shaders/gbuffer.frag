#version 450

#ifdef AR_BINDLESS_MATERIALS
#extension GL_EXT_nonuniform_qualifier : require
layout(set = 0, binding = 0) uniform texture2D images[];
layout(set = 0, binding = 1) uniform sampler nearestRepeat;
#else
layout(set = 0, binding = 0) uniform sampler2D baseColor;
layout(set = 0, binding = 1) uniform sampler2D metallicRoughness;
#endif
#ifdef AR_STATIC_INDIRECT
#extension GL_GOOGLE_include_directive : require
#include "static_indirect_scene.glsl"
layout(location = 2) flat in uint materialIndex;
layout(location = 3) in vec4 viewTangentAndSign;
layout(std430, set = 1, binding = 1) readonly buffer Materials {
    StaticMaterial materials[];
};
#endif
layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 viewNormal;
layout(location = 0) out vec4 preview;
layout(location = 1) out vec4 gBaseColor;
layout(location = 2) out vec4 gNormal;
layout(location = 3) out vec2 gMaterial;
layout(location = 4) out vec4 gEmissiveAo;

#ifndef AR_STATIC_INDIRECT
layout(push_constant) uniform Draw {
    mat4 clipFromModel;
    vec4 normalColumn0;
    vec4 normalColumn1;
    vec4 normalColumn2;
    vec4 baseColorFactor;
} draw;
#endif

void main() {
    vec3 shadingNormal = normalize(viewNormal);
    vec3 emissive = vec3(0.0);
    float ao = 1.0;
#if defined(AR_STATIC_INDIRECT)
    StaticMaterial material = materials[materialIndex];
    uint flags = material.flagsAndMeta.x;
    vec2 sampleUv = uv * material.uvScaleOffset.xy + material.uvScaleOffset.zw;
    // BaseColor and Emissive views use hardware VK_FORMAT_R8G8B8A8_SRGB so texture() returns linear RGB.
    vec4 baseTex = texture(sampler2D(images[nonuniformEXT(material.textureSlots0.x)], nearestRepeat), sampleUv);
    vec4 mrTex = texture(sampler2D(images[nonuniformEXT(material.textureSlots0.y)], nearestRepeat), sampleUv);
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
            vec3 mapNormal = texture(sampler2D(images[nonuniformEXT(material.textureSlots0.z)], nearestRepeat), sampleUv).xyz * 2.0 - 1.0;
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
        emissive *= texture(sampler2D(images[nonuniformEXT(material.textureSlots0.w)], nearestRepeat), sampleUv).rgb;
    }
    if ((flags & 4u) != 0u) {
        float occ = texture(sampler2D(images[nonuniformEXT(material.textureSlots1.x)], nearestRepeat), sampleUv).r;
        ao = mix(1.0, occ, clamp(material.metallicRoughnessAoCutoff.z, 0.0, 1.0));
    }
    vec4 linear = baseTex * baseFactor;
    vec2 materialOut = mrTex.bg * dataFactor;
#else
#ifdef AR_BINDLESS_MATERIALS
    uint slots = uint(draw.normalColumn2.w);
    vec4 baseTex = texture(sampler2D(images[nonuniformEXT(slots & 255u)], nearestRepeat), uv);
    vec4 mrTex = texture(sampler2D(images[nonuniformEXT(slots >> 8u)], nearestRepeat), uv);
#else
    vec4 baseTex = texture(baseColor, uv);
    vec4 mrTex = texture(metallicRoughness, uv);
#endif
    vec4 linear = baseTex * draw.baseColorFactor;
    vec2 materialOut = mrTex.bg * vec2(draw.normalColumn0.w, draw.normalColumn1.w);
#endif
    gBaseColor = linear;
    gNormal = vec4(shadingNormal, 0.0);
    gMaterial = materialOut;
    gEmissiveAo = vec4(min(max(emissive, vec3(0.0)), vec3(65504.0)), ao);
    preview = vec4(linear.rgb, 1.0);
}
