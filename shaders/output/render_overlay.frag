#version 450
#include "common/bindless_access.glsl"
#include "shared/params/OutputParams.h"

layout(push_constant) uniform RenderOverlayPush {
    RenderOverlayPushParams params;
} pc;

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec4 inColor;

layout(location = 0) out vec4 outColor;

vec3 srgbToLinear(vec3 c) {
    vec3 low = c / 12.92;
    vec3 high = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(high, low, lessThanEqual(c, vec3(0.04045)));
}

void main() {
    vec4 texel = arSample2D(pc.params.textureSlot, pc.params.samplerSlot, inUv);
    vec4 color = inColor;
    if ((pc.params.flags & 1u) != 0u) {
        color.rgb = srgbToLinear(clamp(color.rgb, 0.0, 1.0));
    }
    if ((pc.params.flags & 2u) != 0u) {
        texel.rgb = srgbToLinear(clamp(texel.rgb, 0.0, 1.0));
    }
    outColor = color * texel;
}
