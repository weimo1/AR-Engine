#version 450
// TransparentForwardPass.cpp / OitPasses.cpp (read-only Reverse-Z depth, flipped-Y viewport)
// Variants (shaders.json variant_groups "transparent", shared vertex/fragment interface location 0..5):
//   - TRANSPARENT_VERTEX            : PackedStaticVertex + InstanceGpu[] + FrameGpu -> world pos/normal/tangent
//   - TRANSPARENT_FORWARD_FRAGMENT  : sorted far-to-near premultiplied alpha blend onto loaded LightingHDR
//   - TRANSPARENT_OIT_ACCUM_FRAGMENT: McGuire & Bavoil weighted blended OIT MRT (Accum RGBA16F + Revealage R16F)
// Buffers: instancesSlot (InstanceGpu[]), materialsSlot (MaterialGpu[]), frameSlot (FrameGpu),
//          lightSlot (LightGpu), localLightsSlot (LocalLightGpu[])

#if (defined(TRANSPARENT_VERTEX) + defined(TRANSPARENT_FORWARD_FRAGMENT) + \
     defined(TRANSPARENT_OIT_ACCUM_FRAGMENT)) != 1
#error Select exactly one transparent program selector
#endif

#ifdef TRANSPARENT_VERTEX
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/FrameGpu.h"
#include "shared/InstanceGpu.h"
#include "shared/params/TransparencyParams.h"

layout(push_constant) uniform Push {
    RenderTransparentPushParams params;
} pc;

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec3 normal;
layout(location = 3) in vec4 tangent;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 outWorldPos;
layout(location = 2) out vec3 outWorldNormal;
layout(location = 3) out vec4 outWorldTangentAndSign;
layout(location = 4) flat out uint outMaterialIndex;
layout(location = 5) flat out float outDetSign;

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
    vec4 worldPos4 = item.modelMatrix * vec4(position, 1.0);
    gl_Position = frame.viewProj * worldPos4;
    outUv = uv;
    outWorldPos = worldPos4.xyz;
    mat3 worldNormalMat =
        mat3(item.normalColumn0.xyz, item.normalColumn1.xyz, item.normalColumn2.xyz);
    outWorldNormal = worldNormalMat * normal;
    float detSign = determinant(mat3(item.modelMatrix)) < 0.0 ? -1.0 : 1.0;
    outWorldTangentAndSign = vec4(mat3(item.modelMatrix) * tangent.xyz, tangent.w * detSign);
    outMaterialIndex = item.materialIndex;
    outDetSign = detSign;
}
#endif // TRANSPARENT_VERTEX

#if defined(TRANSPARENT_FORWARD_FRAGMENT) || defined(TRANSPARENT_OIT_ACCUM_FRAGMENT)
#include "common/transparent_surface.glsl"
#include "shared/FrameGpu.h"
#include "shared/LightGpu.h"
#include "shared/MaterialGpu.h"
#include "shared/params/TransparencyParams.h"

layout(push_constant) uniform Push {
    RenderTransparentPushParams params;
} pc;

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inWorldPos;
layout(location = 2) in vec3 inWorldNormal;
layout(location = 3) in vec4 inWorldTangentAndSign;
layout(location = 4) flat in uint inMaterialIndex;
layout(location = 5) flat in float inDetSign;
#endif

#ifdef TRANSPARENT_FORWARD_FRAGMENT
layout(location = 0) out vec4 outHdrColor;
#ifdef TRANSPARENT_REACTIVE
layout(location = 1) out float outReactive;
#endif

void main() {
    ArTransparentSurface s = arEvaluateTransparentSurface(
        pc.params,
        inUv,
        inWorldPos,
        inWorldNormal,
        inWorldTangentAndSign,
        inMaterialIndex,
        inDetSign);
    outHdrColor = vec4(s.radiance * s.alpha, s.alpha);
#ifdef TRANSPARENT_REACTIVE
    // Blended via ONE / ONE_MINUS_SRC_ALPHA so multi-layer coverage accumulates cleanly as
    // a + (1 - a) * old without relying on HDR color alpha.
    outReactive = clamp(s.alpha, 0.0, 1.0);
#endif
}
#endif // TRANSPARENT_FORWARD_FRAGMENT

#ifdef TRANSPARENT_OIT_ACCUM_FRAGMENT
layout(location = 0) out vec4 outAccum;
layout(location = 1) out float outRevealage;

void main() {
    ArTransparentSurface s = arEvaluateTransparentSurface(
        pc.params,
        inUv,
        inWorldPos,
        inWorldNormal,
        inWorldTangentAndSign,
        inMaterialIndex,
        inDetSign);
    if (s.alpha <= 1e-6) {
        discard;
    }

    // Reverse-Z-aware, FP16-safe McGuire & Bavoil (2013) weighted blended OIT weight:
    // Uses smooth linear view distance when camera looks along -Z (viewDepth > 0), and falls back
    // to Reverse-Z gl_FragCoord.z (1 = near, 0 = far) for identity/ortho test projections.
    float depthFactor = (s.viewDepth > 1e-4)
                            ? (1.0 / (1.0 + 0.1 * s.viewDepth * s.viewDepth))
                            : (0.05 + 0.95 * clamp(gl_FragCoord.z, 0.0, 1.0));
    float df3 = depthFactor * depthFactor * depthFactor;
    float rawWeight = clamp(s.alpha * (0.01 + 31.99 * df3), 0.01, 32.0);

    // Precision vs bandwidth policy (RGBA16F 8B/px + R16F 2B/px = 10B/px vs RGBA32F 18B/px):
    // Scale proportionally by normalized depth-alpha weight so each fragment contributes at most
    // 512.0 to RGBA16F (supporting up to 127 overlapping peak-HDR layers below 65504 without
    // overflow), while:
    //   1) leaving normal HDR (maxChannel * alpha <= 16) untouched (headroomScale == 32),
    //   2) keeping single-layer (C*a*w)/(a*w) == C exact across [0, 65504],
    //   3) preserving near-vs-far depth-weight ratios even between bright HDR layers.
    float normWeight = rawWeight * (1.0 / 32.0);
    float maxChannel = max(s.radiance.r, max(s.radiance.g, s.radiance.b));
    float headroomScale = min(32.0, 512.0 / max(maxChannel * s.alpha, 1.0));
    float w = max(normWeight * headroomScale, 1e-4);
    float aw = s.alpha * w;
    vec3 weightedPremul = min(s.radiance * aw, vec3(512.0));
    outAccum = vec4(weightedPremul, aw);
    outRevealage = s.alpha;
}
#endif // TRANSPARENT_OIT_ACCUM_FRAGMENT
