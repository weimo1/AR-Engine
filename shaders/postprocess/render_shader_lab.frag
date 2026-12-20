#version 450
// ShaderLabPass.cpp / ShaderLabPass -> PostProcess.ShaderLabHdr (RGBA16F, F5 hot-reload experiment)
// Textures: sourceSlot (linear HDR scene), samplerSlot (LinearClamp)
// Parameter mapping (Render Settings -> Shader Lab):
//   P0: Linear HDR luminance threshold (luma >= P0 is classified as bright side)
//   P1: Bright-side gain multiplier
//   P2: Dim-side retention scale [0..1]
//   P3: Bright-side highlight tint mix [0..1]
//   P4..P7: Free experiment floats for your own algorithms

#include "common/effect_prelude.glsl"
#include "shared/params/PostProcessParams.h"

layout(push_constant) uniform RenderShaderLabPush {
    RenderShaderLabPushParams params;
} pc;

layout(location = 0) out vec4 hdrOut;

void main() {
    vec2 invSize = 1.0 / max(vec2(float(pc.params.outputWidth), float(pc.params.outputHeight)), vec2(1.0));
    vec2 uv = gl_FragCoord.xy * invSize;

    vec4 src = arSample2D(pc.params.sourceSlot, pc.params.samplerSlot, uv);
    float luma = dot(src.rgb, vec3(0.2126, 0.7152, 0.0722));

    float threshold = pc.params.p0;
    float brightGain = max(pc.params.p1, 0.0);
    float dimScale = clamp(pc.params.p2, 0.0, 1.0);
    float tintMix = clamp(pc.params.p3, 0.0, 1.0);

    vec3 outColor;
    if (luma >= threshold) {
        vec3 boosted = src.rgb * brightGain;
        vec3 highlight = vec3(1.0, 0.82, 0.25) * max(luma * brightGain, 1.0);
        outColor = mix(boosted, highlight, tintMix);
    } else {
        outColor = src.rgb * dimScale;
    }

    hdrOut = vec4(outColor, src.a);
}
