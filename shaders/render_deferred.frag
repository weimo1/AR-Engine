#version 450
#include "common/lighting.glsl"
#include "shared/FrameGpu.h"
#include "shared/PushConstants.h"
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
layout(push_constant) uniform Push {
    RenderLightingPushParams params;
}
pc;
layout(location = 0) out vec4 hdrColor;

void main() {
    hdrColor = vec4(0.0, 0.0, 0.0, 1.0);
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
    vec3 worldPos = world.xyz / world.w;
    vec3 viewPos = (frame.view * vec4(worldPos, 1.0)).xyz;
    vec3 viewN = arFetch2D(pc.params.normalSlot, pixel, 0).xyz;
    float n2 = dot(viewN, viewN);
    if (n2 <= 1e-8) {
        return;
    }
    viewN *= inversesqrt(n2);
    // Rigid world->view transform: transpose(mat3(view)) maps view directions back to world space.
    mat3 toWorld = transpose(mat3(frame.view));
    vec3 worldNormal = normalize(toWorld * viewN);
    vec3 worldViewDir = normalize(toWorld * normalize(-viewPos));
    vec3 base = arFetch2D(pc.params.baseSlot, pixel, 0).rgb;
    vec2 material = arFetch2D(pc.params.materialSlot, pixel, 0).rg;
    vec4 ea = arFetch2D(pc.params.emissiveSlot, pixel, 0);

    ArSurface surface = arMakeSurface(
        worldPos, worldNormal, worldViewDir, base, material.x, material.y, ea.rgb, ea.a);

    vec3 total = vec3(0.0);
    if ((pc.params.flags & 2u) != 0u) {
        total += arEvaluateIbl(
            surface,
            light,
            pc.params.irradianceSlot,
            pc.params.specularSlot,
            pc.params.brdfSlot,
            pc.params.linearSampler,
            pc.params.environmentRotation);
    }

    float visibility = 1.0;
    if ((pc.params.flags & 1u) != 0u) {
        visibility = arEvaluateDirectionalShadowVisibility(
            surface.worldPos,
            surface.worldNormal,
            light,
            pc.params.shadowSlot,
            pc.params.shadowSampler,
            pc.params.depthBias,
            pc.params.pcfRadius);
    }
    total += arEvaluateDirectionalLight(surface, light, visibility);

    uint localCount = min(pc.params.localLightCount, kMaxLocalLights);
    for (uint i = 0u; i < localCount; ++i) {
        LocalLightGpu localLight =
            localLightBuffers[nonuniformEXT(pc.params.localLightsSlot)].values[i];
        total += arEvaluateLocalLight(surface, localLight);
    }

    hdrColor.rgb = min(max(total + max(surface.emissive, vec3(0.0)), vec3(0.0)), vec3(65504.0));
}
