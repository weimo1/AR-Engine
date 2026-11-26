#version 460
#extension GL_GOOGLE_include_directive : require
#include "common/environment_math.glsl"

layout(set = 0, binding = 0) uniform sampler2D depthAttachment;
layout(set = 0, binding = 1) uniform samplerCube skyboxEnvironment;

layout(std140, set = 0, binding = 2) uniform LightingFrame {
    mat4 inverseProjection;
    mat4 viewToWorld;
    mat4 lightViewProj;
    vec4 lightDirView;
    vec4 lightColor;
    vec4 shadowParams;
    vec4 skyParams;
} lighting;

layout(location = 0) out vec4 hdrColor;

void main()
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    float depth = texelFetch(depthAttachment, pixel, 0).r;
    // Foreground pixels (depth != 0.0) emit transparent black; premultiplied alpha-over blending
    // (ONE, ONE_MINUS_SRC_ALPHA) preserves existing HDR lighting without requiring
    // DemoteToHelperInvocation (SPIR-V 1.6 discard).
    if (depth != 0.0) {
        hdrColor = vec4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    vec2 targetSize = vec2(textureSize(depthAttachment, 0));
    vec2 ndc = 2.0 * gl_FragCoord.xy / targetSize - 1.0;
    // Reverse-Z near plane (depth = 1.0) guarantees finite view ray even for infinite far plane.
    vec4 viewPos = lighting.inverseProjection * vec4(ndc.x, -ndc.y, 1.0, 1.0);
    vec3 viewDir = normalize(viewPos.xyz / viewPos.w);
    // Rotation-only viewToWorld ignores camera translation for an infinite skybox.
    vec3 worldDir = normalize(mat3(lighting.viewToWorld) * viewDir);
    vec3 rotatedDir = rotateWorldY(worldDir, lighting.skyParams.y);
    vec3 skyRadiance = textureLod(skyboxEnvironment, rotatedDir, 0.0).rgb * lighting.skyParams.x;
    hdrColor = vec4(min(max(skyRadiance, vec3(0.0)), vec3(65504.0)), 1.0);
}
