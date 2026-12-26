#version 450
// GtaoPass.cpp / GtaoMain -> PostProcess.GtaoRaw (R8Unorm visibility in [0, 1])
// Space: View space (RH/ZO, Reverse-Z, negative-height viewport) via common/depth.glsl.
// Textures:
//   - depthSlot    : Main Reverse-Z D32 depth (single mip)
//   - normalSlot   : View-space normal (RGBA16F)
//   - mipDepthSlot : Optional R32F view-depth pyramid (active only under AR_GTAO_DEPTH_MIPS)
// Buffer:
//   - frameSlot    : FrameGpu (view, invViewProj, proj)
#include "common/effect_prelude.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/GtaoParams.h"

layout(push_constant) uniform RenderGtaoPush {
    RenderGtaoPushParams params;
} pc;

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

layout(location = 0) out float aoOut;

#include "common/gtao_eval_core.glsl"

void main() {
    ivec2 extent = ivec2(int(max(pc.params.outputWidth, 1u)), int(max(pc.params.outputHeight, 1u)));
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), extent - ivec2(1));
    aoOut = gtaoEvaluatePixel(pc.params, pixel);
}
