#version 450
#extension GL_EXT_control_flow_attributes : require
// GtaoPass.cpp / GtaoBlur -> PostProcess.GtaoFiltered (R8Unorm edge-preserving bilateral AO)
// Space: View space plane-distance and normal-angle weights over 5x5 neighborhood.
// Shares exact weights and filtering math with render_gtao_blur.comp via common/gtao_blur_core.glsl.
#include "common/effect_prelude.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/GtaoParams.h"

layout(push_constant) uniform RenderGtaoBlurPush {
    RenderGtaoBlurPushParams params;
} pc;

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

layout(location = 0) out float aoOut;

#include "common/gtao_blur_core.glsl"

void main() {
    ivec2 extent = ivec2(int(max(pc.params.outputWidth, 1u)), int(max(pc.params.outputHeight, 1u)));
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), extent - ivec2(1));
    aoOut = gtaoBlurDirectPixel(pc.params, pixel);
}
