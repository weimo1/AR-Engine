#version 450
#include "common/bindless_access.glsl"
#include "common/environment_math.glsl"
#include "shared/FrameGpu.h"
#include "shared/LightGpu.h"
#include "shared/PushConstants.h"
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
}
frameBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Lights {
    LightGpu value;
}
lightBuffers[];
layout(push_constant) uniform Push {
    RenderLightingPushParams params;
}
pc;
layout(location = 0) out vec4 hdrColor;
const float pi = 3.14159265358979323846;
float smithG1(float c, float a2) {
    return 2.0 * c / (c + sqrt(a2 + (1.0 - a2) * c * c));
}
float shadowVisibility(vec3 worldPos, vec3 worldNormal, LightGpu light) {
    vec4 clip =
        light.lightViewProj * vec4(worldPos + worldNormal * light.colorAndShadowBias.w, 1.0);
    if (abs(clip.w) <= 1e-6) {
        return 1.0;
    }
    vec3 ndc = clip.xyz / clip.w;
    vec2 uv = ndc.xy * 0.5 + 0.5;
    if (any(lessThanEqual(uv, vec2(0))) || any(greaterThanEqual(uv, vec2(1))) || ndc.z <= 0.0 ||
        ndc.z >= 1.0) {
        return 1.0;
    }
    vec2 texel = vec2(pc.params.pcfRadius) /
                 vec2(textureSize(gBindlessTex2D[nonuniformEXT(pc.params.shadowSlot)], 0));
    float reference = clamp(ndc.z - pc.params.depthBias, 0.0, 1.0), sum = 0.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            sum += arSampleShadow2D(
                pc.params.shadowSlot, pc.params.shadowSampler, uv + vec2(x, y) * texel, reference);
        }
    }
    return sum / 9.0;
}
void main() {
    hdrColor = vec4(0, 0, 0, 1);
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = arFetch2D(pc.params.depthSlot, pixel, 0).r;
    if (depth == 0.0) {
        return;
    }
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    LightGpu light = lightBuffers[nonuniformEXT(pc.params.lightSlot)].value;
    vec2 extent = vec2(textureSize(gBindlessTex2D[nonuniformEXT(pc.params.depthSlot)], 0));
    vec2 ndc = 2.0 * gl_FragCoord.xy / extent - 1.0;
    vec4 world = frame.invViewProj * vec4(ndc.x, -ndc.y, depth, 1.0);
    if (abs(world.w) <= 1e-8) {
        return;
    }
    vec3 worldPos = world.xyz / world.w, viewPos = (frame.view * vec4(worldPos, 1)).xyz;
    vec3 v = normalize(-viewPos), n = arFetch2D(pc.params.normalSlot, pixel, 0).xyz;
    float n2 = dot(n, n);
    if (n2 <= 1e-8) {
        return;
    }
    n *= inversesqrt(n2);
    float rawNv = dot(n, v);
    if (rawNv < 1e-4) {
        n = rawNv <= -0.999 ? v : normalize(n + v * (1e-4 - rawNv));
    }
    float nv = max(dot(n, v), 1e-4);
    vec3 base = arFetch2D(pc.params.baseSlot, pixel, 0).rgb;
    vec2 material = arFetch2D(pc.params.materialSlot, pixel, 0).rg;
    vec4 ea = arFetch2D(pc.params.emissiveSlot, pixel, 0);
    vec3 f0 = mix(vec3(.04), base, material.x), total = vec3(0);
    mat3 toWorld = transpose(mat3(frame.view));
    vec3 worldNormal = normalize(toWorld * n);
    if ((pc.params.flags & 2u) != 0u) {
        vec3 reflection = toWorld * reflect(-v, n);
        vec3 irradiance = arSampleCubeLod(
                              pc.params.irradianceSlot,
                              pc.params.linearSampler,
                              rotateWorldY(worldNormal, pc.params.environmentRotation),
                              0.0)
                              .rgb *
                          light.envParams.w;
        vec3 prefiltered = arSampleCubeLod(
                               pc.params.specularSlot,
                               pc.params.linearSampler,
                               rotateWorldY(reflection, pc.params.environmentRotation),
                               material.y * light.envParams.z)
                               .rgb *
                           light.envParams.w;
        vec2 integrated =
            arSample2D(pc.params.brdfSlot, pc.params.linearSampler, vec2(nv, material.y)).rg;
        total = irradiance * clamp(ea.a, 0.0, 1.0) * (1.0 - material.x) * (1.0 - f0) * base +
                prefiltered * (f0 * integrated.x + integrated.y);
    }
    vec3 l = mat3(frame.view) * light.directionAndIntensity.xyz;
    float l2 = dot(l, l);
    if (l2 > 1e-8) {
        l *= inversesqrt(l2);
    }
    float nl = dot(n, l);
    if (nl > 0.0 && l2 > 1e-8 && light.directionAndIntensity.w > 0.0) {
        vec3 h = normalize(v + l);
        float nh = clamp(dot(n, h), 0.0, 1.0), vh = clamp(dot(v, h), 0.0, 1.0);
        float alpha = max(material.y * material.y, .002), a2 = alpha * alpha;
        float d = (1.0 - nh * nh) + nh * nh * a2;
        float distribution = a2 / (pi * d * d), masking = smithG1(nl, a2) * smithG1(nv, a2);
        vec3 fresnel = f0 + (1.0 - f0) * pow(1.0 - vh, 5.0);
        vec3 diffuse = (1.0 - material.x) * (1.0 - fresnel) * base / pi;
        vec3 specular = distribution * masking * fresnel / max(4.0 * nl * nv, 1e-5);
        float visibility =
            (pc.params.flags & 1u) != 0u ? shadowVisibility(worldPos, worldNormal, light) : 1.0;
        total += visibility * light.colorAndShadowBias.rgb * light.directionAndIntensity.w * nl *
                 (diffuse + specular);
    }
    hdrColor.rgb = min(max(total + max(ea.rgb, vec3(0)), vec3(0)), vec3(65504.0));
}
