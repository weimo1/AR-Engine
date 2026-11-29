#version 450
#include "common/bindless_access.glsl"
#include "shared/PushConstants.h"

layout(push_constant) uniform ShadowCubePush {
    ShadowCubePushParams params;
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
    // Left half (vUv.x < 0.5): in-bounds UV (0.5, 0.5) exercises hardware LessOrEqual depth compare.
    // Right half (vUv.x >= 0.5): out-of-bounds UV (1.5, 1.5) verifies ClampToBorder +
    // FloatOpaqueWhite returns lit 1.0 outside the shadow map frustum.
    vec2 shadowUv = (vUv.x < 0.5) ? vec2(0.5, 0.5) : vec2(1.5, 1.5);
    float shadow = arSampleShadow2D(
        pc.params.shadowDepthSlot,
        pc.params.shadowSamplerSlot,
        shadowUv,
        pc.params.refDepth);
    vec4 env = arSampleCubeLod(
        pc.params.envCubeSlot,
        pc.params.envSamplerSlot,
        pc.params.sampleDirAndPad.xyz,
        pc.params.envMip);
    vec3 lit = env.rgb * mix(1.0, shadow, pc.params.shadowWeight);
    outColor = vec4(lit, shadow);
}
