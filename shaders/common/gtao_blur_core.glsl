// Shared 5x5 depth/normal-aware bilateral filter core for GTAO (consumed by Fragment
// render_gtao_blur.frag and Compute render_gtao_blur.comp Direct / Shared-Memory variants).
// Requires prior inclusion of:
//   - common/effect_prelude.glsl (arFetch2D, arPixelToUv, arUvToNdc, arLinearizeDepthReverseZ)
//   - shared/FrameGpu.h
//   - shared/params/GtaoParams.h
//   - frameBuffers[] readonly SSBO declaration
#ifndef AR_SHADERS_COMMON_GTAO_BLUR_CORE_GLSL
#define AR_SHADERS_COMMON_GTAO_BLUR_CORE_GLSL

// exp(-0.18 * d^2) for offsets 0, 1 and 2.
const float kGtaoBlurSpatial[3] = float[3](1.0, 0.8352702114, 0.4867522560);

float gtaoBlurSampleWeight(
    vec3 centerViewPos,
    float centerLinearZ,
    vec3 centerNormal,
    bool hasCenterNormal,
    float planeSigma,
    float depthSigma,
    float invProjX,
    float invProjY,
    ivec2 extent,
    ivec2 sPix,
    float sLinearZ,
    vec3 sNormal,
    bool hasSNormal,
    int dx,
    int dy) {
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

    float w = kGtaoBlurSpatial[abs(dx)] * kGtaoBlurSpatial[abs(dy)] * wDepth;
    if (hasCenterNormal && hasSNormal) {
        float cosine = clamp(dot(centerNormal, sNormal), 0.0, 1.0);
        float cosine2 = cosine * cosine;
        float cosine4 = cosine2 * cosine2;
        w *= cosine4 * cosine4;
    }
    return w;
}

float gtaoBlurDirectPixel(RenderGtaoBlurPushParams params, ivec2 pixel) {
    ivec2 extent = ivec2(int(max(params.outputWidth, 1u)), int(max(params.outputHeight, 1u)));

    float centerDepth = arFetch2D(params.depthSlot, pixel, 0).r;
    if (arIsBackgroundDepth(centerDepth)) {
        return 1.0;
    }

    FrameGpu frame = frameBuffers[nonuniformEXT(params.frameSlot)].value;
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

    vec3 centerNormal = arFetch2D(params.normalSlot, pixel, 0).xyz;
    float cnLenSq = dot(centerNormal, centerNormal);
    bool hasCenterNormal = cnLenSq > 1e-8;
    if (hasCenterNormal) {
        centerNormal *= inversesqrt(cnLenSq);
    }

    float centerAo = arFetch2D(params.rawAoSlot, pixel, 0).r;
    float planeSigma = max(centerLinearZ * 0.03, 0.015);
    float depthSigma = max(centerLinearZ * 0.04, 0.02);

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
            float sDepth = arFetch2D(params.depthSlot, sPix, 0).r;
            if (arIsBackgroundDepth(sDepth)) {
                continue;
            }
            float sLinearZ = arLinearizeDepthReverseZ(sDepth, nearPlane, farPlane);
            vec3 sNormal = vec3(0.0);
            bool hasSNormal = false;
            if (hasCenterNormal) {
                sNormal = arFetch2D(params.normalSlot, sPix, 0).xyz;
                float snLenSq = dot(sNormal, sNormal);
                if (snLenSq > 1e-8) {
                    sNormal *= inversesqrt(snLenSq);
                    hasSNormal = true;
                }
            }
            float w = gtaoBlurSampleWeight(
                centerViewPos,
                centerLinearZ,
                centerNormal,
                hasCenterNormal,
                planeSigma,
                depthSigma,
                invProjX,
                invProjY,
                extent,
                sPix,
                sLinearZ,
                sNormal,
                hasSNormal,
                dx,
                dy);
            if (w > 1e-5) {
                aoSum += arFetch2D(params.rawAoSlot, sPix, 0).r * w;
                weightSum += w;
            }
        }
    }

    return clamp(aoSum / max(weightSum, 1e-5), 0.0, 1.0);
}

#endif // AR_SHADERS_COMMON_GTAO_BLUR_CORE_GLSL
