#version 450
#include "common/bindless_access.glsl"
#include "shared/PushConstants.h"

layout(push_constant) uniform Push {
    RenderOitCompositePushParams params;
}
pc;

layout(location = 0) out vec4 outHdrColor;

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    vec4 accum = arFetch2D(pc.params.accumSlot, pixel, 0);
    float revealage = arFetch2D(pc.params.revealageSlot, pixel, 0).r;
    if (isnan(revealage) || isinf(revealage) || any(isnan(accum)) || any(isinf(accum))) {
        discard;
    }
    revealage = clamp(revealage, 0.0, 1.0);
    if (revealage >= 0.99999 || accum.a <= 1e-6) {
        discard;
    }
    vec3 avgColor = clamp(accum.rgb / max(accum.a, 1e-5), vec3(0.0), vec3(65504.0));
    float opacity = clamp(1.0 - revealage, 0.0, 1.0);
    outHdrColor = vec4(avgColor * opacity, opacity);
}
