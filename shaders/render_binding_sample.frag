#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "common/bindless_access.glsl"

layout(location = 0) in vec2 screenUv;
layout(location = 0) out vec4 outColor;

layout(push_constant) uniform BindingSamplePush {
    uint defaultTextureSlot;
    uint slot1TextureSlot;
    uint blueTextureSlot;
    uint nearestSamplerSlot;
    uint linearSamplerSlot;
} pc;

void main() {
    uint material = uint(clamp(floor(screenUv.x * 4.0), 0.0, 3.0));
    uint texSlot = pc.defaultTextureSlot;
    uint sampSlot = pc.nearestSamplerSlot;
    if (material == 1u) {
        texSlot = pc.slot1TextureSlot;
    } else if (material == 2u) {
        texSlot = pc.blueTextureSlot;
    } else if (material == 3u) {
        texSlot = pc.slot1TextureSlot;
        sampSlot = pc.linearSamplerSlot;
    }
    vec2 uv = vec2(material == 3u ? 0.5 : 0.49, 0.5);
    outColor = texture(
        sampler2D(
            gBindlessTex2D[nonuniformEXT(texSlot)],
            gBindlessSamplers[nonuniformEXT(sampSlot)]),
        uv);
}
