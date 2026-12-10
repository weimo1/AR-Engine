// Convenience prelude for authoring new fullscreen / compute effect shaders (GTAO, HZB, post-FX).
// Usage:
//   #version 450
//   #include "common/effect_prelude.glsl"
#ifndef AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL
#define AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL

#include "common/bindless_access.glsl"
#include "common/reverse_z.glsl"

// Returns mip-0 texture dimensions in pixels for a bindless 2D texture slot.
ivec2 arTexSize2D(uint texSlot, int lod) {
    return textureSize(gBindlessTex2D[nonuniformEXT(texSlot)], lod);
}

// Reconstructs view-space position from UV in [0, 1] and Reverse-Z NDC depth in [0, 1].
// Matches AR Engine RH/ZO convention with negative viewport height.
vec3 arReconstructViewPos(vec2 uv, float reverseZDepth, mat4 inverseProjection) {
    vec2 ndc = uv * 2.0 - 1.0;
    vec4 viewPos = inverseProjection * vec4(ndc.x, -ndc.y, reverseZDepth, 1.0);
    return viewPos.xyz / max(viewPos.w, 1e-6);
}

// Converts Reverse-Z NDC depth [1=near, 0=far] to positive linear view-space distance.
float arLinearizeDepthReverseZ(float reverseZDepth, float nearPlane, float farPlane) {
    return (nearPlane * farPlane) / max(nearPlane + reverseZDepth * (farPlane - nearPlane), 1e-6);
}

#endif // AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL
