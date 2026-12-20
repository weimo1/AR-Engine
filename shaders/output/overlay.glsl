#version 450
// OverlayPass.cpp / OverlayPass -> Final color target (Load over scene or Clear UI-only, per-draw scissor)
// Variants (shaders.json variant_groups "overlay"):
//   - OVERLAY_VERTEX   : OverlayVertex (2D px pos, uv, rgba8 color) -> NDC via scale/translate
//   - OVERLAY_FRAGMENT : textureSlot (UI atlas / viewport), samplerSlot (LinearClamp), dual-bit sRGB decode flags

#if (defined(OVERLAY_VERTEX) + defined(OVERLAY_FRAGMENT)) != 1
#error Select exactly one stage: OVERLAY_VERTEX or OVERLAY_FRAGMENT
#endif

#ifdef OVERLAY_VERTEX
#include "shared/params/OutputParams.h"

layout(push_constant) uniform RenderOverlayPush {
    RenderOverlayPushParams params;
} pc;

layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec4 inColor;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec4 outColor;

void main() {
    outUv = inUv;
    outColor = inColor;
    vec2 scale = vec2(pc.params.scaleX, pc.params.scaleY);
    vec2 translate = vec2(pc.params.translateX, pc.params.translateY);
    gl_Position = vec4(inPosition * scale + translate, 0.0, 1.0);
}
#endif // OVERLAY_VERTEX

#ifdef OVERLAY_FRAGMENT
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
#endif // OVERLAY_FRAGMENT
