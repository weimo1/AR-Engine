#version 450
#include "common/bindless_access.glsl"
#include "shared/PushConstants.h"

layout(push_constant) uniform DisplayPush {
    DisplayPushParams params;
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
    vec2 uv = clamp(vUv, 0.0, 1.0);
    vec4 hdr = arSample2D(pc.params.hdrImageSlot, pc.params.linearSamplerSlot, uv);
    vec3 scaled = max(hdr.rgb * pc.params.exposureScale, vec3(0.0));
    vec3 mapped = scaled / (vec3(1.0) + scaled);
    if (pc.params.gamma > 0.0) {
        mapped = pow(mapped, vec3(1.0 / pc.params.gamma));
    }
    outColor = vec4(mapped, hdr.a);
}
