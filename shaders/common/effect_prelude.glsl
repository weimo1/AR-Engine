// Convenience prelude for authoring new fullscreen / compute effect shaders (GTAO, HZB, post-FX).
// Usage:
//   #version 450
//   #include "common/effect_prelude.glsl"
#ifndef AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL
#define AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL

#include "common/bindless_access.glsl"
#include "common/depth.glsl"
#include "common/reverse_z.glsl"

// Returns mip-0 texture dimensions in pixels for a bindless 2D texture slot.
ivec2 arTexSize2D(uint texSlot, int lod) {
    return textureSize(gBindlessTex2D[nonuniformEXT(texSlot)], lod);
}

// Reconstructs view-space position from UV in [0, 1] and Reverse-Z NDC depth in [0, 1].
// Matches AR Engine RH/ZO convention with negative viewport height.
vec3 arReconstructViewPos(vec2 uv, float reverseZDepth, mat4 inverseProjection) {
    vec3 viewPos;
    if (!arReconstructViewPosition(uv, reverseZDepth, inverseProjection, viewPos)) {
        return vec3(0.0);
    }
    return viewPos;
}

#endif // AR_SHADERS_COMMON_EFFECT_PRELUDE_GLSL
