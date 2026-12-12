// Shared world-space PBR lighting (Cook-Torrance GGX, Directional + PCF Shadow, IBL, and bounded
// glTF KHR_lights_punctual Point & Spot lights). Reused across Deferred, Forward, and OIT passes.
#ifndef AR_SHADERS_COMMON_LIGHTING_GLSL
#define AR_SHADERS_COMMON_LIGHTING_GLSL

#include "common/bindless_access.glsl"
#include "common/environment_math.glsl"
#include "common/surface.glsl"
#include "shared/LightGpu.h"

const float kArPi = 3.14159265358979323846;

float arSmithG1(float c, float a2) {
    return 2.0 * c / (c + sqrt(a2 + (1.0 - a2) * c * c));
}

// Single-source Cook-Torrance GGX direct lighting evaluation in world space.
// worldL must be a unit vector pointing from the surface toward the light.
vec3 arEvaluateDirectBrdf(ArSurface s, vec3 worldL, vec3 radiance) {
    float nl = dot(s.worldNormal, worldL);
    if (nl <= 0.0) {
        return vec3(0.0);
    }
    vec3 h = s.worldViewDir + worldL;
    float hLenSq = dot(h, h);
    h = hLenSq > 1e-8 ? (h * inversesqrt(hLenSq)) : s.worldNormal;
    float nh = clamp(dot(s.worldNormal, h), 0.0, 1.0);
    float vh = clamp(dot(s.worldViewDir, h), 0.0, 1.0);
    float alpha = max(s.roughness * s.roughness, 0.002);
    float a2 = alpha * alpha;
    float d = (1.0 - nh * nh) + nh * nh * a2;
    float distribution = a2 / (kArPi * d * d);
    float masking = arSmithG1(nl, a2) * arSmithG1(s.nv, a2);
    vec3 fresnel = s.f0 + (1.0 - s.f0) * pow(1.0 - vh, 5.0);
    vec3 diffuse = (1.0 - s.metallic) * (1.0 - fresnel) * s.baseColor / kArPi;
    vec3 specular = distribution * masking * fresnel / max(4.0 * nl * s.nv, 1e-5);
    return radiance * nl * (diffuse + specular);
}

// 3x3 hardware-comparison PCF directional shadow visibility in world space.
float arEvaluateDirectionalShadowVisibility(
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

vec3 arEvaluateIbl(
    ArSurface s,
    LightGpu light,
    uint irradianceSlot,
    uint specularSlot,
    uint brdfSlot,
    uint linearSampler,
    float envRotation) {
    vec3 reflection = reflect(-s.worldViewDir, s.worldNormal);
    vec3 irradiance = arSampleCubeLod(
                          irradianceSlot,
                          linearSampler,
                          rotateWorldY(s.worldNormal, envRotation),
                          0.0)
                          .rgb *
                      light.envParams.w;
    vec3 prefiltered = arSampleCubeLod(
                           specularSlot,
                           linearSampler,
                           rotateWorldY(reflection, envRotation),
                           s.roughness * light.envParams.z)
                           .rgb *
                       light.envParams.w;
    vec2 integrated = arSample2D(brdfSlot, linearSampler, vec2(s.nv, s.roughness)).rg;
    return irradiance * s.ao * (1.0 - s.metallic) * (1.0 - s.f0) * s.baseColor +
           prefiltered * (s.f0 * integrated.x + integrated.y);
}

vec3 arEvaluateDirectionalLight(ArSurface s, LightGpu light, float visibility) {
    float intensity = light.directionAndIntensity.w;
    if (intensity <= 0.0 || visibility <= 0.0) {
        return vec3(0.0);
    }
    vec3 l = light.directionAndIntensity.xyz;
    float l2 = dot(l, l);
    if (l2 <= 1e-8) {
        return vec3(0.0);
    }
    l *= inversesqrt(l2);
    return arEvaluateDirectBrdf(s, l, visibility * light.colorAndShadowBias.rgb * intensity);
}

// glTF KHR_lights_punctual windowed inverse-square attenuation for finite positive range.
// Safe as distance -> 0 (clamps d^2 >= 1e-4) and exact 0 at distance >= range.
float arPunctualRangeAttenuation(float distance, float range) {
    if (range <= 0.0 || distance >= range) {
        return 0.0;
    }
    float ratio = distance / range;
    float r2 = ratio * ratio;
    float r4 = r2 * r2;
    float window = clamp(1.0 - r4, 0.0, 1.0);
    return (window * window) / max(distance * distance, 1e-4);
}

// glTF KHR_lights_punctual squared angular attenuation.
// lightToSurfaceDir and lightWorldDir are unit world-space vectors pointing away from the light.
float arSpotConeAttenuation(
    vec3 lightToSurfaceDir, vec3 lightWorldDir, float cosInner, float cosOuter) {
    float cd = dot(lightWorldDir, lightToSurfaceDir);
    float denom = max(cosInner - cosOuter, 1e-4);
    float angular = clamp((cd - cosOuter) / denom, 0.0, 1.0);
    return angular * angular;
}

vec3 arEvaluateLocalLight(ArSurface s, LocalLightGpu localLight) {
    if (localLight.enabled == 0u || localLight.colorAndIntensity.w <= 0.0) {
        return vec3(0.0);
    }
    float range = localLight.positionAndRange.w;
    if (range <= 0.0) {
        return vec3(0.0);
    }
    vec3 toLight = localLight.positionAndRange.xyz - s.worldPos;
    float distSq = dot(toLight, toLight);
    if (distSq >= range * range) {
        return vec3(0.0);
    }
    float dist = sqrt(distSq);
    vec3 worldL = dist > 1e-5 ? (toLight / dist) : s.worldNormal;
    float attenuation = arPunctualRangeAttenuation(dist, range);
    if (localLight.kind == kLocalLightKindSpot) {
        vec3 spotDir = localLight.directionAndCosOuter.xyz;
        float dirLenSq = dot(spotDir, spotDir);
        if (dirLenSq <= 1e-8) {
            return vec3(0.0);
        }
        spotDir *= inversesqrt(dirLenSq);
        attenuation *= arSpotConeAttenuation(
            -worldL, spotDir, localLight.cosInner, localLight.directionAndCosOuter.w);
    }
    if (attenuation <= 0.0) {
        return vec3(0.0);
    }
    vec3 radiance = localLight.colorAndIntensity.rgb * (localLight.colorAndIntensity.w * attenuation);
    return arEvaluateDirectBrdf(s, worldL, radiance);
}

#endif // AR_SHADERS_COMMON_LIGHTING_GLSL
