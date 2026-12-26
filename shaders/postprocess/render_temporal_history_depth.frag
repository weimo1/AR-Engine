#version 450
// TemporalHistoryExportPass.cpp / ExportHistoryDepth -> ViewHistory.RefDepth (R32Float)
// Stage: Fullscreen Fragment (independent of GTAO)
// Inputs:
//   - depthSlot : Main Reverse-Z D32 scene depth texture
//   - frameSlot : FrameGpu storage buffer (view, invViewProj)
// Output:
//   - location 0 (R32Float): positive linear view-space depth in meters, 0.0 for sky/background.
#include "common/effect_prelude.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/TemporalParams.h"

layout(push_constant) uniform RenderTemporalHistoryDepthPush {
    RenderTemporalHistoryDepthPushParams params;
} pc;

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

layout(location = 0) out float outDepth;

void main() {
    ivec2 dst = ivec2(gl_FragCoord.xy);
    ivec2 extent = ivec2(pc.params.outputWidth, pc.params.outputHeight);
    float depth = arFetch2D(pc.params.depthSlot, dst, 0).r;
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    vec3 pos;
    outDepth = arReconstructViewPosition(
                   arPixelToUv(dst, extent), depth, frame.view * frame.invViewProj, pos)
                   ? max(-pos.z, 0.0)
                   : 0.0;
}
