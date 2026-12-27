#version 450
// DeferredLightingPass.cpp / DeferredLighting -> LightingHDR (RGBA16F, Clear)
// Space: Reconstructs world position from Reverse-Z depth; transforms view-space normal via rigid view matrix.
// Textures:
//   - Required : baseSlot (RGBA8), normalSlot (RGBA16F view-space), materialSlot (RG8),
//                emissiveSlot (RGBA16F), depthSlot (Reverse-Z D32)
//   - Optional : shadowSlot (flags bit 0), irradianceSlot/specularSlot/brdfSlot (flags bit 1),
//                gtaoSlot (flags bit 2; debug vis = flags bit 3)
// Samplers: linearSampler (LinearMipClamp), shadowSampler (comparison)
// Buffers : frameSlot -> FrameGpu, lightSlot -> LightGpu, localLightsSlot -> LocalLightGpu[],
//           shadowCascadeSlot -> ShadowCascadeGpu (optional, flags bit 4)
#include "common/depth.glsl"
#include "common/lighting.glsl"
#include "shared/FrameGpu.h"
#include "shared/LightGpu.h"
#include "shared/ShadowCascadeGpu.h"
#include "shared/params/LightingParams.h"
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
layout(push_constant) uniform Push {
    RenderLightingPushParams params;
}
pc;
layout(location = 0) out vec4 hdrColor;

void main() {
    hdrColor = vec4(0.0, 0.0, 0.0, 1.0);
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = arFetch2D(pc.params.depthSlot, pixel, 0).r;
    if (arIsBackgroundDepth(depth)) {
        if ((pc.params.flags & 8u) != 0u) {
            hdrColor = vec4(1.0, 1.0, 1.0, 1.0);
        }
        return;
    }
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    LightGpu light = lightBuffers[nonuniformEXT(pc.params.lightSlot)].value;
    ivec2 extent = arTexSize2D(pc.params.depthSlot, 0);
    vec2 uv = arPixelToUv(pixel, extent);
    vec3 worldPos;
    if (!arReconstructWorldPosition(uv, depth, frame.invViewProj, worldPos)) {
        return;
    }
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

    float screenSpaceAo = 1.0;
    if ((pc.params.flags & 4u) != 0u) {
        screenSpaceAo = clamp(arFetch2D(pc.params.gtaoSlot, pixel, 0).r, 0.0, 1.0);
    }
    if ((pc.params.flags & 8u) != 0u) {
        hdrColor = vec4(vec3(screenSpaceAo), 1.0);
        return;
    }
    float combinedAo = clamp(ea.a, 0.0, 1.0) * screenSpaceAo;

    ArSurface surface = arMakeSurface(
        worldPos, worldNormal, worldViewDir, base, material.x, material.y, ea.rgb, combinedAo);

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
    ArShadowEvalResult csmResult;
    csmResult.visibility = 1.0;
    csmResult.cascadeIndex = -1;
    csmResult.blendFactor = 0.0;
    const bool useCsm = (pc.params.flags & kShadowFlagCsm) != 0u;
    if (useCsm) {
        ShadowCascadeGpu csm = shadowCascadeBuffers[nonuniformEXT(pc.params.shadowCascadeSlot)].value;
        float viewDepth = max(-viewPos.z, 0.0);
        csmResult = arEvaluateCascadeShadowVisibility(
            surface.worldPos,
            surface.worldNormal,
            viewDepth,
            csm,
            pc.params.shadowSlot,
            pc.params.shadowSampler);
        visibility = csmResult.visibility;
    } else if ((pc.params.flags & kShadowFlagEnabled) != 0u) {
        visibility = arEvaluateDirectionalShadowVisibility(
            surface.worldPos,
            surface.worldNormal,
            light,
            pc.params.shadowSlot,
            pc.params.shadowSampler,
            pc.params.depthBias,
            pc.params.pcfRadius);
        csmResult.visibility = visibility;
    }
    total += arEvaluateDirectionalLight(surface, light, visibility);

    uint localCount = min(pc.params.localLightCount, kMaxLocalLights);
    for (uint i = 0u; i < localCount; ++i) {
        LocalLightGpu localLight =
            localLightBuffers[nonuniformEXT(pc.params.localLightsSlot)].values[i];
        total += arEvaluateLocalLight(surface, localLight);
    }

    vec3 outRgb = min(max(total + max(surface.emissive, vec3(0.0)), vec3(0.0)), vec3(65504.0));
    if (useCsm && (pc.params.flags & kShadowFlagVisualizeCascades) != 0u) {
        outRgb = arApplyCascadeDebugTint(outRgb, csmResult);
    }
    hdrColor.rgb = outRgb;
}
