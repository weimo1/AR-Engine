#version 450
// GtaoDepthPass.cpp / GtaoDepth.<mip> -> Gtao.ViewDepth (R32Float positive view distance, 0 = sky)
// Textures:
//   - sourceSlot : Level 0 = main Reverse-Z D32 depth; Level > 0 = previous R32F view-depth mip
// Buffer:
//   - frameSlot  : Level 0 only -> FrameGpu (view, invViewProj)
#include "common/effect_prelude.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/GtaoParams.h"

layout(push_constant) uniform RenderGtaoDepthPush {
    RenderGtaoDepthPushParams params;
} pc;

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

layout(location = 0) out float outDepth;

// Positive view distance, with zero reserved for empty sky at every level.
void main() {
    ivec2 dst = ivec2(gl_FragCoord.xy);
    ivec2 extent = ivec2(pc.params.outputWidth, pc.params.outputHeight);
    uint slot = pc.params.sourceSlot;
    if (pc.params.level == 0u) {
        float depth = arFetch2D(slot, dst, 0).r;
        FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
        vec3 pos;
        outDepth = arReconstructViewPosition(arPixelToUv(dst, extent), depth,
            frame.view * frame.invViewProj, pos) ? max(-pos.z, 0.0) : 0.0;
        return;
    }

    // Each input view spans only the previous level. Partition odd edges without dropping texels.
    ivec2 src = arTexSize2D(slot, 0);
    ivec2 begin = dst * src / extent;
    ivec2 end = (dst + 1) * src / extent;
    float taps[9];
    int count = 0;
    float farthest = 0.0;
    for (int y = begin.y; y < end.y; ++y) {
        for (int x = begin.x; x < end.x; ++x) {
            float z = arFetch2D(slot, ivec2(x, y), 0).r;
            if (z > 0.0) {
                taps[count++] = z;
                farthest = max(farthest, z);
            }
        }
    }
    // XeGTAO-style far-surface weighting limits foreground expansion across a depth step.
    float radius = max(0.75 * pc.params.radiusMeters, 1e-5);
    float fade = radius * (1.0 - min(pc.params.falloff, 0.99));
    float sum = 0.0;
    float weights = 0.0;
    for (int i = 0; i < count; ++i) {
        float w = clamp((radius - (farthest - taps[i])) / fade, 0.0, 1.0);
        sum += w * taps[i];
        weights += w;
    }
    outDepth = sum / max(weights, 1.0);
}
