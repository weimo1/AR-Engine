// Unified Reverse-Z depth, pixel/UV/NDC coordinate conversion, and View/World position
// reconstruction for AR Engine (RH/ZO projection with negative viewport height).
// Shared by Deferred Lighting, GTAO, HZB, SSR, TAA, and fullscreen/compute effects.
#ifndef AR_SHADERS_COMMON_DEPTH_GLSL
#define AR_SHADERS_COMMON_DEPTH_GLSL

// In Reverse-Z [near=1, far=0], cleared background depth is 0.0.
bool arIsBackgroundDepth(float reverseZDepth) {
    return reverseZDepth <= 0.0;
}

// Converts integer pixel center to normalized UV in [0, 1].
vec2 arPixelToUv(ivec2 pixel, ivec2 extent) {
    return (vec2(pixel) + vec2(0.5)) / max(vec2(extent), vec2(1.0));
}

// Converts normalized UV in [0, 1] (top-left origin) to clip-space XY matching AR Engine's
// negative-height Vulkan viewport convention.
vec2 arUvToNdc(vec2 uv) {
    vec2 ndc = uv * 2.0 - 1.0;
    return vec2(ndc.x, -ndc.y);
}

// Converts Reverse-Z NDC depth [1=near, 0=far] to positive linear view-space distance.
float arLinearizeDepthReverseZ(float reverseZDepth, float nearPlane, float farPlane) {
    return (nearPlane * farPlane) /
           max(nearPlane + reverseZDepth * (farPlane - nearPlane), 1e-6);
}

// Reconstructs view-space position from UV in [0, 1] and Reverse-Z depth.
// Returns false for background pixels or degenerate clip-space W.
bool arReconstructViewPosition(
    vec2 uv, float reverseZDepth, mat4 inverseProjection, out vec3 viewPos) {
    if (arIsBackgroundDepth(reverseZDepth)) {
        viewPos = vec3(0.0);
        return false;
    }
    vec4 v = inverseProjection * vec4(arUvToNdc(uv), reverseZDepth, 1.0);
    if (abs(v.w) <= 1e-8) {
        viewPos = vec3(0.0);
        return false;
    }
    viewPos = v.xyz / v.w;
    return true;
}

// Reconstructs world-space position from UV in [0, 1] and Reverse-Z depth.
// Returns false for background pixels or degenerate clip-space W.
bool arReconstructWorldPosition(
    vec2 uv, float reverseZDepth, mat4 inverseViewProj, out vec3 worldPos) {
    if (arIsBackgroundDepth(reverseZDepth)) {
        worldPos = vec3(0.0);
        return false;
    }
    vec4 w = inverseViewProj * vec4(arUvToNdc(uv), reverseZDepth, 1.0);
    if (abs(w.w) <= 1e-8) {
        worldPos = vec3(0.0);
        return false;
    }
    worldPos = w.xyz / w.w;
    return true;
}

#endif // AR_SHADERS_COMMON_DEPTH_GLSL
