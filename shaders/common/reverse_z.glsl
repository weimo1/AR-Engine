// Shared Reverse-Z view-space position reconstruction (RH/ZO, negative viewport height).
#include "common/depth.glsl"

vec3 reconstructViewPositionReverseZ(
    vec2 fragCoord, vec2 targetSize, float depth, mat4 inverseProjection)
{
    vec2 uv = fragCoord / max(targetSize, vec2(1.0));
    vec3 viewPos;
    if (!arReconstructViewPosition(uv, depth, inverseProjection, viewPos)) {
        return vec3(0.0);
    }
    return viewPos;
}
