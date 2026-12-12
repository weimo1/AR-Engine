#version 450
#include "common/transparent_surface.glsl"

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inWorldPos;
layout(location = 2) in vec3 inWorldNormal;
layout(location = 3) in vec4 inWorldTangentAndSign;
layout(location = 4) flat in uint inMaterialIndex;
layout(location = 5) flat in float inDetSign;

layout(push_constant) uniform Push {
    RenderTransparentPushParams params;
}
pc;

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

    // Cap per-fragment weight by radiance headroom so multi-layer bright HDR never overflows
    // RGBA16F (65504), while keeping single-layer (C*a*w)/(a*w) == C exact and order-independent.
    float maxChannel = max(s.radiance.r, max(s.radiance.g, s.radiance.b));
    float safeMaxWeight = 4096.0 / max(maxChannel * s.alpha, 1.0);
    float w = min(rawWeight, max(safeMaxWeight, 1e-3));
    float aw = s.alpha * w;
    vec3 weightedPremul = min(s.radiance * aw, vec3(4096.0));
    outAccum = vec4(weightedPremul, aw);
    outRevealage = s.alpha;
}
