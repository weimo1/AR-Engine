#version 450
// SkyboxPass.cpp / Skybox -> LightingHDR (RGBA16F, Load + premultiplied blend behind opaque)
// Textures: depthSlot (Reverse-Z D32, 0.0 = sky), environmentSlot (Cube HDR), samplerSlot (LinearMipClamp)
// Buffer  : frameSlot -> FrameGpu (invViewProj, cameraPosAndTime)
#include "common/bindless_access.glsl"
#include "common/environment_math.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/AtmosphereParams.h"
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
}
frames[];
layout(push_constant) uniform Push {
    RenderSkyboxPushParams params;
}
pc;
layout(location = 0) out vec4 hdrColor;
void main() {
    hdrColor = vec4(0);
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    if (arFetch2D(pc.params.depthSlot, pixel, 0).r != 0.0) {
        return;
    }
    FrameGpu frame = frames[nonuniformEXT(pc.params.frameSlot)].value;
    vec2 size = vec2(arTexSize2D(pc.params.depthSlot, 0));
    vec2 ndc = 2.0 * gl_FragCoord.xy / size - 1.0;
    vec4 nearPoint = frame.invViewProj * vec4(ndc.x, -ndc.y, 1.0, 1.0);
    vec3 direction = nearPoint.xyz - frame.cameraPosAndTime.xyz * nearPoint.w;
    if (dot(direction, direction) <= 1e-12) {
        return;
    }
    vec3 rotated = rotateWorldY(normalize(direction), pc.params.rotationRadians);
    vec3 radiance =
        arSampleCubeLod(pc.params.environmentSlot, pc.params.samplerSlot, rotated, 0.0).rgb *
        pc.params.intensity;
    hdrColor = vec4(clamp(radiance, vec3(0), vec3(65504)), 1);
}
