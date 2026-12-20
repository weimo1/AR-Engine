#version 450
// OitPasses.cpp / OitComposite -> LightingHDR (RGBA16F, Load + premultiplied alpha blend)
// Textures: accumSlot (RGBA16F weighted color sum), revealageSlot (R16F transmittance product)
#include "common/bindless_access.glsl"
#include "shared/params/TransparencyParams.h"

layout(push_constant) uniform Push {
    RenderOitCompositePushParams params;
}
pc;

layout(location = 0) out vec4 outHdrColor;

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec4 accum = arFetch2D(pc.params.accumSlot, pixel, 0);
    float revealage = arFetch2D(pc.params.revealageSlot, pixel, 0).r;
    if (isnan(revealage) || isnan(accum.a)) {
        discard;
    }
    revealage = isinf(revealage) ? 0.0 : clamp(revealage, 0.0, 1.0);
    if (revealage >= 0.99999 || (!isinf(accum.a) && accum.a <= 1e-6)) {
        discard;
    }
    // Graceful saturation if pathological >127 extreme-HDR layers ever saturate RGBA16F:
    // never discard/vanish transparent pixels on +Inf; preserve chromatic direction within FP16.
    vec3 avgColor;
    if (isinf(accum.a) || any(isinf(accum.rgb))) {
        vec3 saturated = vec3(
            isinf(accum.r) ? 65504.0 : (isnan(accum.r) ? 0.0 : max(accum.r, 0.0)),
            isinf(accum.g) ? 65504.0 : (isnan(accum.g) ? 0.0 : max(accum.g, 0.0)),
            isinf(accum.b) ? 65504.0 : (isnan(accum.b) ? 0.0 : max(accum.b, 0.0)));
        float denom = isinf(accum.a) ? 65504.0 : max(accum.a, 1e-5);
        avgColor = clamp(saturated / denom, vec3(0.0), vec3(65504.0));
    } else {
        vec3 safeRgb = vec3(
            isnan(accum.r) ? 0.0 : max(accum.r, 0.0),
            isnan(accum.g) ? 0.0 : max(accum.g, 0.0),
            isnan(accum.b) ? 0.0 : max(accum.b, 0.0));
        avgColor = clamp(safeRgb / max(accum.a, 1e-5), vec3(0.0), vec3(65504.0));
    }
    float opacity = clamp(1.0 - revealage, 0.0, 1.0);
    outHdrColor = vec4(avgColor * opacity, opacity);
}
