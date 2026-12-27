// Shared GTAO horizon-search evaluation core (consumed by Fragment render_gtao.frag and
// Compute render_gtao_eval.comp so both paths share identical math, noise, LOD and heuristics).
// Requires prior inclusion of:
//   - common/effect_prelude.glsl (arFetch2D, arPixelToUv, arUvToNdc, arReconstructViewPosition)
//   - shared/FrameGpu.h
//   - shared/params/GtaoParams.h
//   - frameBuffers[] readonly SSBO declaration
#ifndef AR_SHADERS_COMMON_GTAO_EVAL_CORE_GLSL
#define AR_SHADERS_COMMON_GTAO_EVAL_CORE_GLSL

const float kGtaoPi = 3.14159265359;
const float kGtaoHalfPi = 1.57079632679;

const uint kGtaoThicknessNone = 0u;
const uint kGtaoThicknessFlowerDecay = 1u;
const uint kGtaoThicknessXeGtaoComp = 2u;

// Deterministic spatial Interleaved Gradient Noise (no temporal frame dependency).
float gtaoInterleavedGradientNoise(vec2 pixel) {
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
struct GtaoDepthFootprint {
    int mip;
    float nextWeight;
};

GtaoDepthFootprint gtaoDepthFootprint(RenderGtaoPushParams params, float offsetPx) {
#ifdef AR_GTAO_DEPTH_MIPS
    float lod = log2(offsetPx) - 2.0;
    int last = int(params.maxDepthMip);
    if (params.smoothDepthLod != 0u) {
        // Center a half-octave transition on each existing switch (8, 16, 32, 64 px).
        int fine = int(floor(lod - 0.25));
        if (fine >= 0 && fine < last) {
            float boundary = float(fine + 1);
            return GtaoDepthFootprint(fine, smoothstep(boundary - 0.25, boundary + 0.25, lod));
        }
    }
    return GtaoDepthFootprint(clamp(int(floor(lod)), 0, last), 0.0);
#else
    return GtaoDepthFootprint(0, 0.0);
#endif
}

struct GtaoHorizonSearch {
    vec3 origin;
    vec3 viewDir;
    float falloffStart;
    float invFalloffRange;
    uint thicknessMode;
    float thicknessHeuristic;
};

// Update positive angular horizon distance `curAngle` in [0, tangent] (smaller = stronger occlusion).
//   - kGtaoThicknessNone: exact original extremum search (bit-identical to T131.5 baseline).
//   - kGtaoThicknessFlowerDecay: Flower-style weak-sample decay for in-radius samples behind thin
//     foreground occluders; out-of-radius samples do not decay existing valid occlusion.
//   - kGtaoThicknessXeGtaoComp: Intel XeGTAO view-Z falloff distance elongation:
//     falloffDist = length(vec3(delta.x, delta.y, delta.z * (1 + thinOccluderCompensation))).
float gtaoUpdateHorizon(
    GtaoHorizonSearch search, vec3 pos, float tangent, float curAngle) {
    vec3 delta = pos - search.origin;
    float distSq = dot(delta, delta);
    if (distSq <= 1e-6) {
        return curAngle;
    }
    float dist = sqrt(distSq);

    float falloffDist = dist;
    if (search.thicknessMode == kGtaoThicknessXeGtaoComp && search.thicknessHeuristic > 0.0) {
        float zScale = 1.0 + search.thicknessHeuristic;
        falloffDist = length(vec3(delta.x, delta.y, delta.z * zScale));
    }

    float falloff =
        clamp(1.0 - (falloffDist - search.falloffStart) * search.invFalloffRange, 0.0, 1.0);
    if (falloff <= 0.0) {
        return curAngle;
    }

    float cosH = clamp(dot(delta / dist, search.viewDir), -1.0, 1.0);
    float rawAngle = acos(cosH);

    if (search.thicknessMode == kGtaoThicknessFlowerDecay && search.thicknessHeuristic > 0.0) {
        float clampedAngle = min(tangent, rawAngle);
        // Flower: angH = mix(angH, bestAng, falloffH); here falloff = 1 - falloffH.
        float candidate = mix(curAngle, clampedAngle, falloff);
        if (candidate < curAngle) {
            return candidate;
        }
        // Decay strength in [0, 1] corresponds to Flower's (1.0 - kGTAOThickness).
        float decay = clamp(search.thicknessHeuristic, 0.0, 1.0);
        return mix(curAngle, candidate, decay);
    }

    float candidate = min(tangent, mix(tangent, rawAngle, falloff));
    return min(curAngle, candidate);
}

#ifdef AR_GTAO_DEPTH_MIPS
float gtaoUpdateMipHorizon(
    RenderGtaoPushParams params,
    GtaoHorizonSearch search,
    vec2 uv,
    ivec2 extent,
    vec3 ray,
    int mip,
    float tangent,
    float curAngle) {
    ivec2 size = max(extent >> mip, ivec2(1));
    float z = arFetch2D(params.mipDepthSlot, ivec2(uv * vec2(size)), mip).r;
    if (z <= 0.0) {
        return curAngle;
    }
    return gtaoUpdateHorizon(search, ray * (-z / ray.z), tangent, curAngle);
}
#endif

float gtaoSampleAndUpdateHorizon(
    RenderGtaoPushParams params,
    GtaoHorizonSearch search,
    ivec2 pixel,
    ivec2 extent,
    mat4 invProj,
    GtaoDepthFootprint footprint,
    float tangent,
    float curAngle) {
    if (any(lessThan(pixel, ivec2(0))) || any(greaterThanEqual(pixel, extent))) {
        return curAngle;
    }
    vec2 uv = arPixelToUv(pixel, extent);
#ifdef AR_GTAO_DEPTH_MIPS
    vec3 ray = (invProj * vec4(arUvToNdc(uv), 1.0, 1.0)).xyz;
    if (abs(ray.z) < 1e-8) {
        return curAngle;
    }
    float fine =
        gtaoUpdateMipHorizon(params, search, uv, extent, ray, footprint.mip, tangent, curAngle);
    if (footprint.nextWeight <= 0.0) {
        return fine;
    }
    // Mixing depths across a silhouette would invent a surface between foreground and wall.
    float coarse = gtaoUpdateMipHorizon(
        params, search, uv, extent, ray, footprint.mip + 1, tangent, curAngle);
    return mix(fine, coarse, footprint.nextWeight);
#else
    vec3 pos;
    float depth = arFetch2D(params.depthSlot, pixel, 0).r;
    if (!arReconstructViewPosition(uv, depth, invProj, pos)) {
        return curAngle;
    }
    return gtaoUpdateHorizon(search, pos, tangent, curAngle);
#endif
}

float gtaoEvaluatePixel(RenderGtaoPushParams params, ivec2 pixel) {
    ivec2 extent = ivec2(int(max(params.outputWidth, 1u)), int(max(params.outputHeight, 1u)));

    float centerDepth = arFetch2D(params.depthSlot, pixel, 0).r;
    if (arIsBackgroundDepth(centerDepth)) {
        return 1.0;
    }

    vec3 viewN = arFetch2D(params.normalSlot, pixel, 0).xyz;
    float nLenSq = dot(viewN, viewN);
    if (nLenSq <= 1e-8) {
        return 1.0;
    }
    viewN *= inversesqrt(nLenSq);

    FrameGpu frame = frameBuffers[nonuniformEXT(params.frameSlot)].value;
    mat4 invProj = frame.view * frame.invViewProj;
    vec2 centerUv = arPixelToUv(pixel, extent);
    vec3 viewPos;
    if (!arReconstructViewPosition(centerUv, centerDepth, invProj, viewPos)) {
        return 1.0;
    }

    float viewDist = max(-viewPos.z, 1e-3);
    vec3 viewDir = normalize(-viewPos);
    // Tiny normal bias prevents depth-quantization self-occlusion on tilted flat surfaces.
    vec3 originPos = viewPos + viewN * (viewDist * 1e-3);

    float radius = max(params.radiusMeters, 1e-3);
    float projScale = 0.5 * float(extent.y) * abs(frame.proj[1][1]);
    float maxRadiusPx = float(params.maxScreenRadiusPx > 0u ? params.maxScreenRadiusPx : 64u);
    float screenRadiusPx = clamp(radius * projScale / viewDist, 2.0, maxRadiusPx);

    float falloffStart = radius * clamp(params.falloff, 0.0, 0.99);
    float invFalloffRange = 1.0 / max(radius - falloffStart, 1e-4);

    GtaoHorizonSearch search = GtaoHorizonSearch(
        originPos,
        viewDir,
        falloffStart,
        invFalloffRange,
        params.thicknessMode,
        max(params.thicknessHeuristic, 0.0));

    float noiseAngle = gtaoInterleavedGradientNoise(vec2(pixel));
    float noiseJitter = gtaoInterleavedGradientNoise(vec2(pixel) + vec2(17.0, 31.0));
    // AO-05: Optional 24-phase spatiotemporal IGN sequence (6 angular rotations x 4 radial offsets,
    // matching Flower / XeGTAO). When temporalFlags == 0, remains bit-identical to T131.5 baseline.
    if ((params.temporalFlags & 1u) != 0u) {
        const float kTemporalRots[6] = float[6](60.0, 300.0, 180.0, 240.0, 120.0, 0.0);
        const float kTemporalOffsets[4] = float[4](0.1, 0.6, 0.35, 0.85);
        uint phase = params.temporalPhase % 24u;
        noiseAngle = fract(noiseAngle + kTemporalRots[phase % 6u] * (1.0 / 360.0));
        noiseJitter = fract(noiseJitter + kTemporalOffsets[(phase / 6u) % 4u] * 0.25);
    }

    float visibilitySum = 0.0;
    int validSlices = 0;

    // Uniform per draw/dispatch. Keep noise, radial distribution and filtering identical
    // across budgets to isolate angular vs. radial undersampling.
    int sliceCount = int(params.sliceCount);
    int stepsPerSide = int(params.stepsPerSide);
    for (int slice = 0; slice < sliceCount; ++slice) {
        float phi = (float(slice) + noiseAngle) * (kGtaoPi / float(sliceCount));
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

        // Positive angular distances from viewDir on each half-slice (initialized to tangent plane).
        float tangentPos = kGtaoHalfPi + n;
        float tangentNeg = kGtaoHalfPi - n;
        float curAnglePos = tangentPos;
        float curAngleNeg = tangentNeg;

        for (int stepIdx = 0; stepIdx < stepsPerSide; ++stepIdx) {
            float t = (float(stepIdx) + 0.5 + 0.5 * (noiseJitter - 0.5)) / float(stepsPerSide);
            float sampleOffsetPx = max(t * t * screenRadiusPx, 1.0);

            GtaoDepthFootprint footprint = gtaoDepthFootprint(params, sampleOffsetPx);
            vec2 offset = omega * sampleOffsetPx;
            ivec2 positive = ivec2(round(vec2(pixel) + offset));
            ivec2 negative = ivec2(round(vec2(pixel) - offset));
            curAnglePos = gtaoSampleAndUpdateHorizon(
                params, search, positive, extent, invProj, footprint, tangentPos, curAnglePos);
            curAngleNeg = gtaoSampleAndUpdateHorizon(
                params, search, negative, extent, invProj, footprint, tangentNeg, curAngleNeg);
        }

        float h1 = clamp(-curAngleNeg, n - kGtaoHalfPi, n + kGtaoHalfPi);
        float h2 = clamp(curAnglePos, n - kGtaoHalfPi, n + kGtaoHalfPi);

        visibilitySum += projNormalLen * gtaoIntegrateArc(h1, h2, n);
        ++validSlices;
    }

    // Jimenez et al. 2016: (1/pi) * integral ||n_p(phi)|| * integrateArc(n-pi/2, n+pi/2, n) dphi == 1.
    // Divide by slice count (not sum(projNormalLen)) so tilted planes do not overestimate visibility.
    float rawAo = (validSlices > 0) ? clamp(visibilitySum / float(validSlices), 0.0, 1.0) : 1.0;
    return pow(rawAo, max(params.strength, 0.0));
}

#endif // AR_SHADERS_COMMON_GTAO_EVAL_CORE_GLSL
