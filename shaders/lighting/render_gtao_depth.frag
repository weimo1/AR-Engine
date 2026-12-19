#version 450
#include "common/depth.glsl"
#include "common/effect_prelude.glsl"
#include "shared/FrameGpu.h"
#include "shared/params/LightingParams.h"

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];
layout(push_constant) uniform RenderGtaoDepthPush {
    RenderGtaoDepthPushParams params;
} pc;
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
    ivec2 src = textureSize(gBindlessTex2D[nonuniformEXT(slot)], 0);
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
