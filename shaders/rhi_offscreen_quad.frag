#version 450
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D gSampledImages[];
layout(set = 0, binding = 4) uniform sampler gSamplers[];

layout(push_constant) uniform Push {
    uint sampledImageSlot;
    uint samplerSlot;
    uint pad0;
    uint pad1;
} pc;

layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = texture(
        sampler2D(
            gSampledImages[nonuniformEXT(pc.sampledImageSlot)],
            gSamplers[nonuniformEXT(pc.samplerSlot)]),
        clamp(vUv, 0.0, 1.0));
}
