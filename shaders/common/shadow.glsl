// Shared directional shadow visibility evaluation (Single Shadow baseline + Stable 4-Cascade CSM).
// Reused by Deferred (render_deferred.frag), Sorted Forward, and Weighted Blended OIT (transparent_surface.glsl).
#ifndef AR_SHADERS_COMMON_SHADOW_GLSL
#define AR_SHADERS_COMMON_SHADOW_GLSL

#include "common/bindless_access.glsl"
#include "shared/LightGpu.h"
#include "shared/ShadowCascadeGpu.h"

struct ArShadowEvalResult {
    float visibility;
    int cascadeIndex;
    float blendFactor;
};

// Existing 3x3 hardware-comparison PCF single directional shadow map evaluation.
float arEvaluateSingleShadowVisibility(
    vec3 worldPos,
    vec3 worldNormal,
    LightGpu light,
    uint shadowSlot,
    uint shadowSampler,
    float depthBias,
    float pcfRadius) {
    vec4 clip = light.lightViewProj * vec4(worldPos + worldNormal * light.colorAndShadowBias.w, 1.0);
    if (abs(clip.w) <= 1e-6) {
        return 1.0;
    }
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (any(lessThanEqual(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0))) || ndc.z <= 0.0 ||
        ndc.z >= 1.0) {
        return 1.0;
    }
    vec2 texel =
        vec2(pcfRadius) / vec2(textureSize(gBindlessTex2D[nonuniformEXT(shadowSlot)], 0));
    float reference = clamp(ndc.z - depthBias, 0.0, 1.0);
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            sum += arSampleShadow2D(shadowSlot, shadowSampler, uv + vec2(x, y) * texel, reference);
        }
    }
    return sum / 9.0;
}

// Samples one cascade layer of the D32Sfloat 2D shadow array using hardware comparison + 3x3 PCF.
// Returns 1.0 safely whenever coordinates fall outside the frustum or shadow map border.
float arSampleShadowCascadeLayer(
    vec3 worldPos,
    vec3 worldNormal,
    ShadowCascadeGpu csm,
    uint cascadeIndex,
    uint shadowArraySlot,
    uint shadowSampler) {
    vec4 splitBias = csm.splitAndBias[cascadeIndex];
    vec4 texelBlend = csm.texelAndBlend[cascadeIndex];
    vec3 biasedPos = worldPos + worldNormal * splitBias.z;
    vec4 clip = csm.lightViewProj[cascadeIndex] * vec4(biasedPos, 1.0);
    if (abs(clip.w) <= 1e-6) {
        return 1.0;
    }
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (any(lessThanEqual(uv, vec2(0.0))) || any(greaterThanEqual(uv, vec2(1.0))) || ndc.z <= 0.0 ||
        ndc.z >= 1.0) {
        return 1.0;
    }

    float reference = clamp(ndc.z - splitBias.w, 0.0, 1.0);
    float layer = float(cascadeIndex);
    float pcfRadius = max(csm.params.z, 0.0);
    if (pcfRadius <= 1e-5) {
        return arSampleShadow2DArray(shadowArraySlot, shadowSampler, uv, layer, reference);
    }

    vec2 texel = vec2(pcfRadius * texelBlend.y);
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            sum += arSampleShadow2DArray(
                shadowArraySlot, shadowSampler, uv + vec2(x, y) * texel, layer, reference);
        }
    }
    return sum / 9.0;
}

// Positive linear view-depth cascade selection, smooth dual-cascade boundary blending, and far fade.
ArShadowEvalResult arEvaluateCascadeShadowVisibility(
    vec3 worldPos,
    vec3 worldNormal,
    float viewDepth,
    ShadowCascadeGpu csm,
    uint shadowArraySlot,
    uint shadowSampler) {
    ArShadowEvalResult res;
    res.visibility = 1.0;
    res.cascadeIndex = -1;
    res.blendFactor = 0.0;

    uint count = min(csm.meta.x, kMaxShadowCascadesGpu);
    float maxDist = csm.params.x;
    if (count == 0u || viewDepth <= 0.0 || viewDepth >= maxDist) {
        return res;
    }

    uint selected = count - 1u;
    for (uint i = 0u; i < count; ++i) {
        if (viewDepth <= csm.splitAndBias[i].y) {
            selected = i;
            break;
        }
    }
    res.cascadeIndex = int(selected);

    float vis = arSampleShadowCascadeLayer(
        worldPos, worldNormal, csm, selected, shadowArraySlot, shadowSampler);

    // Dual-cascade transition blend near the far boundary of cascade `selected`.
    float splitFar = csm.splitAndBias[selected].y;
    float blendWidth = csm.texelAndBlend[selected].z;
    if (selected + 1u < count && blendWidth > 1e-4 && viewDepth > (splitFar - blendWidth)) {
        float t = clamp((viewDepth - (splitFar - blendWidth)) / blendWidth, 0.0, 1.0);
        float blend = smoothstep(0.0, 1.0, t);
        float nextVis = arSampleShadowCascadeLayer(
            worldPos, worldNormal, csm, selected + 1u, shadowArraySlot, shadowSampler);
        vis = mix(vis, nextVis, blend);
        res.blendFactor = blend;
    }

    // Smooth far-end fadeout into unshadowed (1.0) near maxShadowDistance.
    float farFadeStart = csm.params.y;
    if (farFadeStart < maxDist && viewDepth > farFadeStart) {
        float fadeT = clamp((viewDepth - farFadeStart) / max(maxDist - farFadeStart, 1e-4), 0.0, 1.0);
        vis = mix(vis, 1.0, smoothstep(0.0, 1.0, fadeT));
    }

    res.visibility = vis;
    return res;
}

vec3 arCascadePaletteColor(int cascadeIndex) {
    if (cascadeIndex == 0) {
        return vec3(0.18, 0.85, 0.25); // Cascade 0: green
    }
    if (cascadeIndex == 1) {
        return vec3(0.95, 0.85, 0.15); // Cascade 1: yellow
    }
    if (cascadeIndex == 2) {
        return vec3(0.95, 0.45, 0.12); // Cascade 2: orange
    }
    if (cascadeIndex == 3) {
        return vec3(0.92, 0.18, 0.22); // Cascade 3: red
    }
    return vec3(0.28, 0.42, 0.65); // Out of max shadow distance: cool blue-gray
}

vec3 arApplyCascadeDebugTint(vec3 litColor, ArShadowEvalResult shadowRes) {
    vec3 tint = arCascadePaletteColor(shadowRes.cascadeIndex);
    if (shadowRes.cascadeIndex >= 0 && shadowRes.cascadeIndex < 3 && shadowRes.blendFactor > 0.0) {
        vec3 nextTint = arCascadePaletteColor(shadowRes.cascadeIndex + 1);
        tint = mix(tint, nextTint, shadowRes.blendFactor);
    }
    return mix(litColor, tint * (0.35 + 0.65 * shadowRes.visibility), 0.55);
}

#endif // AR_SHADERS_COMMON_SHADOW_GLSL
