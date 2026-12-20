#version 450
#extension GL_EXT_control_flow_attributes : require
// GtaoPass.cpp / GtaoBlur -> PostProcess.GtaoFiltered (R8Unorm edge-preserving bilateral AO)
// Space: View space plane-distance and normal-angle weights over 5x5 neighborhood.
// Textures:
//   - rawAoSlot  : Unfiltered R8 visibility from GtaoMain
//   - depthSlot  : Main Reverse-Z D32 depth
//   - normalSlot : View-space normal (RGBA16F)
// Buffer:
//   - frameSlot  : FrameGpu (proj, nearFarAndFlags)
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

void main() {
    ivec2 extent = ivec2(int(max(pc.params.outputWidth, 1u)), int(max(pc.params.outputHeight, 1u)));
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), extent - ivec2(1));

    float centerDepth = arFetch2D(pc.params.depthSlot, pixel, 0).r;
    if (arIsBackgroundDepth(centerDepth)) {
        aoOut = 1.0;
        return;
    }

    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    float nearPlane = max(frame.nearFarAndFlags.x, 1e-4);
    float farPlane = max(frame.nearFarAndFlags.y, nearPlane + 1e-3);
    float centerLinearZ = arLinearizeDepthReverseZ(centerDepth, nearPlane, farPlane);
    float invProjX = 1.0 / max(abs(frame.proj[0][0]), 1e-6);
    float invProjY = 1.0 / max(abs(frame.proj[1][1]), 1e-6);
    vec2 centerNdc = arUvToNdc(arPixelToUv(pixel, extent));
    vec3 centerViewPos = vec3(
        centerNdc.x * invProjX * centerLinearZ,
        centerNdc.y * invProjY * centerLinearZ,
        -centerLinearZ);

    vec3 centerNormal = arFetch2D(pc.params.normalSlot, pixel, 0).xyz;
    float cnLenSq = dot(centerNormal, centerNormal);
    bool hasCenterNormal = cnLenSq > 1e-8;
    if (hasCenterNormal) {
        centerNormal *= inversesqrt(cnLenSq);
    }

    float centerAo = arFetch2D(pc.params.rawAoSlot, pixel, 0).r;
    float planeSigma = max(centerLinearZ * 0.03, 0.015);
    float depthSigma = max(centerLinearZ * 0.04, 0.02);

    // exp(-0.18 * d^2) for offsets 0, 1 and 2. The spatial Gaussian is separable;
    // depth and normal weights still use the full 2D neighborhood.
    const float spatial[3] = float[3](1.0, 0.8352702114, 0.4867522560);
    float aoSum = centerAo;
    float weightSum = 1.0;

    [[unroll]] for (int dy = -2; dy <= 2; ++dy) {
        [[unroll]] for (int dx = -2; dx <= 2; ++dx) {
            if (dx == 0 && dy == 0) {
                continue;
            }
            ivec2 sPix = pixel + ivec2(dx, dy);
            if (sPix.x < 0 || sPix.x >= extent.x || sPix.y < 0 || sPix.y >= extent.y) {
                continue;
            }
            float sDepth = arFetch2D(pc.params.depthSlot, sPix, 0).r;
            if (arIsBackgroundDepth(sDepth)) {
                continue;
            }
            float sLinearZ = arLinearizeDepthReverseZ(sDepth, nearPlane, farPlane);
            float wDepth = 1.0;
            if (hasCenterNormal) {
                // Plane-distance weight preserves smooth tilted walls while rejecting depth steps.
                vec2 sNdc = arUvToNdc(arPixelToUv(sPix, extent));
                vec3 sViewPos = vec3(
                    sNdc.x * invProjX * sLinearZ,
                    sNdc.y * invProjY * sLinearZ,
                    -sLinearZ);
                float planeDist = abs(dot(sViewPos - centerViewPos, centerNormal));
                wDepth = exp(-planeDist / planeSigma);
            } else {
                float depthDiff = abs(sLinearZ - centerLinearZ);
                wDepth = exp(-depthDiff / depthSigma);
            }

            float w = spatial[abs(dx)] * spatial[abs(dy)] * wDepth;
            if (hasCenterNormal) {
                vec3 sNormal = arFetch2D(pc.params.normalSlot, sPix, 0).xyz;
                float snLenSq = dot(sNormal, sNormal);
                if (snLenSq > 1e-8) {
                    sNormal *= inversesqrt(snLenSq);
                    float cosine = clamp(dot(centerNormal, sNormal), 0.0, 1.0);
                    float cosine2 = cosine * cosine;
                    float cosine4 = cosine2 * cosine2;
                    w *= cosine4 * cosine4;
                }
            }

            if (w > 1e-5) {
                aoSum += arFetch2D(pc.params.rawAoSlot, sPix, 0).r * w;
                weightSum += w;
            }
        }
    }

    aoOut = clamp(aoSum / max(weightSum, 1e-5), 0.0, 1.0);
}
