// Shared world-space transparent surface evaluation (material decode, normal map, IBL, directional
// shadow, and bounded KHR_lights_punctual Point/Spot lights). Reused verbatim by T110 Forward
// Transparency and T111 Weighted Blended OIT; output blending stays in each pass's fragment entry.
#ifndef AR_SHADERS_COMMON_TRANSPARENT_SURFACE_GLSL
#define AR_SHADERS_COMMON_TRANSPARENT_SURFACE_GLSL

#include "common/lighting.glsl"
#include "common/material_alpha.glsl"
#include "shared/FrameGpu.h"
#include "shared/ShadowCascadeGpu.h"
#include "shared/params/TransparencyParams.h"

layout(set = 0, binding = 2, std430) readonly buffer Materials {
    MaterialGpu values[];
}
materialBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
}
frameBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Lights {
    LightGpu value;
}
lightBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer LocalLights {
    LocalLightGpu values[];
}
localLightBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer ShadowCascades {
    ShadowCascadeGpu value;
}
shadowCascadeBuffers[];

struct ArTransparentSurface {
    vec3 radiance;
    float alpha;
    float viewDepth;
};

ArTransparentSurface arEvaluateTransparentSurface(
    RenderTransparentPushParams params,
    vec2 uv,
    vec3 worldPos,
    vec3 worldNormal,
    vec4 worldTangentAndSign,
    uint materialIndex,
    float detSign) {
    MaterialGpu material = materialBuffers[nonuniformEXT(params.materialsSlot)].values[materialIndex];
    vec2 sampleUv = arMaterialSampleUv(material, uv);
    vec4 linear = arSampleMaterialBaseColor(material, sampleUv, params.materialSampler);
    float alpha = clamp(linear.a, 0.0, 1.0);
    if (alpha <= 1e-6) {
        return ArTransparentSurface(vec3(0.0), 0.0, 0.0);
    }

    float nLenSq = dot(worldNormal, worldNormal);
    vec3 shadingNormal = nLenSq > 1e-8 ? (worldNormal * inversesqrt(nLenSq)) : vec3(0.0, 1.0, 0.0);
    uint flags = material.flagsAndMeta.x;
    // Single-sided PSOs already select FrontFace::Clockwise for mirrored instances (detSign < 0),
    // so hardware culling guarantees front faces without flipping here. Double-sided PSOs keep a
    // fixed CounterClockwise FrontFace, so mirrored instances invert gl_FrontFacing.
    if ((flags & 8u) != 0u) {
        bool isFront = (detSign < 0.0) ? !gl_FrontFacing : gl_FrontFacing;
        if (!isFront) {
            shadingNormal = -shadingNormal;
        }
    }
    if ((flags & 1u) != 0u) {
        vec3 tangent =
            worldTangentAndSign.xyz - shadingNormal * dot(shadingNormal, worldTangentAndSign.xyz);
        float tangentLenSq = dot(tangent, tangent);
        if (tangentLenSq > 1e-8) {
            tangent *= inversesqrt(tangentLenSq);
            vec3 bitangent = cross(shadingNormal, tangent) * worldTangentAndSign.w;
            vec3 mapNormal =
                arSampleMaterialTexture(material.textureSlots0.z, params.materialSampler, sampleUv).xyz * 2.0 -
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

    vec4 mrTex = arSampleMaterialTexture(material.textureSlots0.y, params.materialSampler, sampleUv);
    vec2 materialMr = mrTex.bg * material.metallicRoughnessAoCutoff.xy;

    vec3 emissive = material.emissiveFactorAndNormalScale.xyz;
    if ((flags & 2u) != 0u) {
        emissive *= arSampleMaterialTexture(material.textureSlots0.w, params.materialSampler, sampleUv).rgb;
    }
    float ao = 1.0;
    if ((flags & 4u) != 0u) {
        float occ = arSampleMaterialTexture(material.textureSlots1.x, params.materialSampler, sampleUv).r;
        ao = mix(1.0, occ, clamp(material.metallicRoughnessAoCutoff.z, 0.0, 1.0));
    }

    FrameGpu frame = frameBuffers[nonuniformEXT(params.frameSlot)].value;
    LightGpu light = lightBuffers[nonuniformEXT(params.lightSlot)].value;
    vec3 viewPos = (frame.view * vec4(worldPos, 1.0)).xyz;
    float viewPosLenSq = dot(viewPos, viewPos);
    mat3 toWorld = transpose(mat3(frame.view));
    vec3 worldViewDir = viewPosLenSq > 1e-10
                            ? normalize(toWorld * (-viewPos * inversesqrt(viewPosLenSq)))
                            : shadingNormal;
    float viewDepth = max(-viewPos.z, 0.0);

    ArSurface surface = arMakeSurface(
        worldPos,
        shadingNormal,
        worldViewDir,
        linear.rgb,
        materialMr.x,
        materialMr.y,
        emissive,
        ao);

    vec3 total = vec3(0.0);
    if ((params.flags & 2u) != 0u) {
        total += arEvaluateIbl(
            surface,
            light,
            params.irradianceSlot,
            params.specularSlot,
            params.brdfSlot,
            params.linearSampler,
            params.environmentRotation);
    }

    float visibility = 1.0;
    ArShadowEvalResult csmResult;
    csmResult.visibility = 1.0;
    csmResult.cascadeIndex = -1;
    csmResult.blendFactor = 0.0;
    const bool useCsm = (params.flags & kShadowFlagCsm) != 0u;
    if (useCsm) {
        ShadowCascadeGpu csm = shadowCascadeBuffers[nonuniformEXT(params.shadowCascadeSlot)].value;
        csmResult = arEvaluateCascadeShadowVisibility(
            surface.worldPos,
            surface.worldNormal,
            viewDepth,
            csm,
            params.shadowSlot,
            params.shadowSampler);
        visibility = csmResult.visibility;
    } else if ((params.flags & kShadowFlagEnabled) != 0u) {
        visibility = arEvaluateDirectionalShadowVisibility(
            surface.worldPos,
            surface.worldNormal,
            light,
            params.shadowSlot,
            params.shadowSampler,
            params.depthBias,
            params.pcfRadius);
        csmResult.visibility = visibility;
    }
    total += arEvaluateDirectionalLight(surface, light, visibility);

    uint localCount = min(params.localLightCount, kMaxLocalLights);
    for (uint i = 0u; i < localCount; ++i) {
        LocalLightGpu localLight =
            localLightBuffers[nonuniformEXT(params.localLightsSlot)].values[i];
        total += arEvaluateLocalLight(surface, localLight);
    }

    vec3 radiance = min(max(total + max(surface.emissive, vec3(0.0)), vec3(0.0)), vec3(65504.0));
    if (useCsm && (params.flags & kShadowFlagVisualizeCascades) != 0u) {
        radiance = arApplyCascadeDebugTint(radiance, csmResult);
    }
    return ArTransparentSurface(radiance, alpha, viewDepth);
}

#endif // AR_SHADERS_COMMON_TRANSPARENT_SURFACE_GLSL
