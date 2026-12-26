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

const float kPi = 3.14159265359;
const float kHalfPi = 1.57079632679;

// Deterministic spatial Interleaved Gradient Noise (no temporal frame dependency).
float interleavedGradientNoise(vec2 pixel) {
    return fract(52.9829189 * fract(dot(pixel, vec2(0.06711056, 0.00583715))));
}

float gtaoIntegrateArc(float h1, float h2, float n) {
    float cosN = cos(n);
    float sinN = sin(n);
    float a = -cos(2.0 * h1 - n) + cosN + 2.0 * h1 * sinN;
    float b = -cos(2.0 * h2 - n) + cosN + 2.0 * h2 * sinN;
    return 0.25 * (a + b);
}

// Both sides of a slice use the same footprint. A zero weight needs one fetch only.
struct DepthFootprint {
    int mip;
    float nextWeight;
};

DepthFootprint depthFootprint(float offsetPx) {
#ifdef AR_GTAO_DEPTH_MIPS
    float lod = log2(offsetPx) - 2.0;
    int last = int(pc.params.maxDepthMip);
    if (pc.params.smoothDepthLod != 0u) {
        // Center a half-octave transition on each existing switch (8, 16, 32, 64 px).
        int fine = int(floor(lod - 0.25));
        if (fine >= 0 && fine < last) {
            float boundary = float(fine + 1);
            return DepthFootprint(fine, smoothstep(boundary - 0.25, boundary + 0.25, lod));
        }
    }
    return DepthFootprint(clamp(int(floor(lod)), 0, last), 0.0);
#else
    return DepthFootprint(0, 0.0);
#endif
}

struct HorizonSearch {
    vec3 origin;
    vec3 viewDir;
    float falloffStart;
    float invFalloffRange;
};

// Work in positive angular distances on both sides. The tangent is the unoccluded limit.
float horizonAngle(HorizonSearch search, vec3 pos, float tangent) {
    vec3 delta = pos - search.origin;
    float distSq = dot(delta, delta);
    if (distSq <= 1e-6) {
        return tangent;
    }
    float dist = sqrt(distSq);
    float falloff = clamp(1.0 - (dist - search.falloffStart) * search.invFalloffRange, 0.0, 1.0);
    if (falloff <= 0.0) {
        return tangent;
    }
    float cosH = clamp(dot(delta / dist, search.viewDir), -1.0, 1.0);
    return min(tangent, mix(tangent, acos(cosH), falloff));
}

#ifdef AR_GTAO_DEPTH_MIPS
float mipHorizon(HorizonSearch search, vec2 uv, ivec2 extent, vec3 ray, int mip, float tangent) {
    ivec2 size = max(extent >> mip, ivec2(1));
    float z = arFetch2D(pc.params.mipDepthSlot, ivec2(uv * vec2(size)), mip).r;
    if (z <= 0.0) {
        return tangent;
    }
    return horizonAngle(search, ray * (-z / ray.z), tangent);
}
#endif

float sampleHorizon(HorizonSearch search, ivec2 pixel, ivec2 extent, mat4 invProj,
                    DepthFootprint footprint, float tangent) {
    if (any(lessThan(pixel, ivec2(0))) || any(greaterThanEqual(pixel, extent))) {
        return tangent;
    }
    vec2 uv = arPixelToUv(pixel, extent);
#ifdef AR_GTAO_DEPTH_MIPS
    vec3 ray = (invProj * vec4(arUvToNdc(uv), 1.0, 1.0)).xyz;
    if (abs(ray.z) < 1e-8) {
        return tangent;
    }
    float fine = mipHorizon(search, uv, extent, ray, footprint.mip, tangent);
    if (footprint.nextWeight <= 0.0) {
        return fine;
    }
    // Mixing depths across a silhouette would invent a surface between foreground and wall.
    float coarse = mipHorizon(search, uv, extent, ray, footprint.mip + 1, tangent);
    return mix(fine, coarse, footprint.nextWeight);
#else
    vec3 pos;
    float depth = arFetch2D(pc.params.depthSlot, pixel, 0).r;
    if (!arReconstructViewPosition(uv, depth, invProj, pos)) {
        return tangent;
    }
    return horizonAngle(search, pos, tangent);
#endif
}

void main() {
    ivec2 extent = ivec2(int(max(pc.params.outputWidth, 1u)), int(max(pc.params.outputHeight, 1u)));
    ivec2 pixel = clamp(ivec2(gl_FragCoord.xy), ivec2(0), extent - ivec2(1));

    float centerDepth = arFetch2D(pc.params.depthSlot, pixel, 0).r;
    if (arIsBackgroundDepth(centerDepth)) {
        aoOut = 1.0;
        return;
    }

    vec3 viewN = arFetch2D(pc.params.normalSlot, pixel, 0).xyz;
    float nLenSq = dot(viewN, viewN);
    if (nLenSq <= 1e-8) {
        aoOut = 1.0;
        return;
    }
    viewN *= inversesqrt(nLenSq);

    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    mat4 invProj = frame.view * frame.invViewProj;
    vec2 centerUv = arPixelToUv(pixel, extent);
    vec3 viewPos;
    if (!arReconstructViewPosition(centerUv, centerDepth, invProj, viewPos)) {
        aoOut = 1.0;
        return;
    }

    float viewDist = max(-viewPos.z, 1e-3);
    vec3 viewDir = normalize(-viewPos);
    // Tiny normal bias prevents depth-quantization self-occlusion on tilted flat surfaces.
    vec3 originPos = viewPos + viewN * (viewDist * 1e-3);

    float radius = max(pc.params.radiusMeters, 1e-3);
    float projScale = 0.5 * float(extent.y) * abs(frame.proj[1][1]);
    float screenRadiusPx = clamp(radius * projScale / viewDist, 2.0, 64.0);

    float falloffStart = radius * clamp(pc.params.falloff, 0.0, 0.99);
    float invFalloffRange = 1.0 / max(radius - falloffStart, 1e-4);

    HorizonSearch search = HorizonSearch(originPos, viewDir, falloffStart, invFalloffRange);

    float noiseAngle = interleavedGradientNoise(vec2(pixel));
    float noiseJitter = interleavedGradientNoise(vec2(pixel) + vec2(17.0, 31.0));

    float visibilitySum = 0.0;
    int validSlices = 0;

    // Uniform per draw. Keep the noise, radial distribution and filtering identical
    // across budgets to isolate angular vs. radial undersampling.
    int sliceCount = int(pc.params.sliceCount);
    int stepsPerSide = int(pc.params.stepsPerSide);
    for (int slice = 0; slice < sliceCount; ++slice) {
        float phi = (float(slice) + noiseAngle) * (kPi / float(sliceCount));
        // Screen-space march direction (Y down in pixel coordinates, Y up in view space).
        vec2 omega = vec2(cos(phi), sin(phi));
        vec3 sliceDir = vec3(omega.x, -omega.y, 0.0);

        vec3 orthoDir = sliceDir - dot(sliceDir, viewDir) * viewDir;
        vec3 axis = cross(sliceDir, viewDir);
        float axisLenSq = dot(axis, axis);
        if (axisLenSq <= 1e-8) {
            continue;
        }
        axis *= inversesqrt(axisLenSq);

        vec3 projNormal = viewN - axis * dot(viewN, axis);
        float projNormalLen = length(projNormal);
        if (projNormalLen <= 1e-5) {
            continue;
        }
        vec3 projNormalNorm = projNormal / projNormalLen;
        float cosN = clamp(dot(projNormalNorm, viewDir), -1.0, 1.0);
        float signN = sign(dot(orthoDir, projNormalNorm));
        float n = signN * acos(cosN);

        // Initialize horizon angles to the surface tangent plane (no occlusion).
        float h1 = n - kHalfPi;
        float h2 = n + kHalfPi;

        for (int stepIdx = 0; stepIdx < stepsPerSide; ++stepIdx) {
            float t = (float(stepIdx) + 0.5 + 0.5 * (noiseJitter - 0.5)) / float(stepsPerSide);
            float sampleOffsetPx = max(t * t * screenRadiusPx, 1.0);

            DepthFootprint footprint = depthFootprint(sampleOffsetPx);
            vec2 offset = omega * sampleOffsetPx;
            ivec2 positive = ivec2(round(vec2(pixel) + offset));
            ivec2 negative = ivec2(round(vec2(pixel) - offset));
            h2 = min(h2, sampleHorizon(search, positive, extent, invProj, footprint, kHalfPi + n));
            h1 = max(h1, -sampleHorizon(search, negative, extent, invProj, footprint, kHalfPi - n));
        }

        h1 = clamp(h1, n - kHalfPi, n + kHalfPi);
        h2 = clamp(h2, n - kHalfPi, n + kHalfPi);

        visibilitySum += projNormalLen * gtaoIntegrateArc(h1, h2, n);
        ++validSlices;
    }

    // Jimenez et al. 2016: (1/pi) * integral ||n_p(phi)|| * integrateArc(n-pi/2, n+pi/2, n) dphi == 1.
    // Divide by slice count (not sum(projNormalLen)) so tilted planes do not overestimate visibility.
    float rawAo = (validSlices > 0) ? clamp(visibilitySum / float(validSlices), 0.0, 1.0) : 1.0;
    aoOut = pow(rawAo, max(pc.params.strength, 0.0));
}
