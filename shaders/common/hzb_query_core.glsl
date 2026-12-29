// Single-source conservative frustum test & Reverse-Z HZB AABB occlusion query core.
// Shared across:
//   - shaders/geometry/render_hzb_occlusion_query.comp (T140 diagnostic query)
//   - shaders/geometry/render_hzb_cull.comp            (T141 current-frame GPU occlusion cull)
//   - shaders/geometry/render_hzb_twopass_classify.comp(T142 stage-1 main/retest split)
//   - shaders/geometry/render_hzb_twopass_retest.comp  (T142 stage-3 post occlusion retest)
#ifndef AR_SHADERS_COMMON_HZB_QUERY_CORE_GLSL
#define AR_SHADERS_COMMON_HZB_QUERY_CORE_GLSL

#include "common/bindless_access.glsl"
#include "shared/FrameGpu.h"
#include "shared/HzbOcclusionGpu.h"
#include "shared/InstanceGpu.h"

bool arHzbIsFiniteFloat(float v) {
    return !isnan(v) && !isinf(v);
}

bool arHzbIsFiniteVec3(vec3 v) {
    return arHzbIsFiniteFloat(v.x) && arHzbIsFiniteFloat(v.y) && arHzbIsFiniteFloat(v.z);
}

bool arHzbIsFiniteVec4(vec4 v) {
    return arHzbIsFiniteVec3(v.xyz) && arHzbIsFiniteFloat(v.w);
}

bool arHzbIsFiniteMat4(mat4 m) {
    return arHzbIsFiniteVec4(m[0]) && arHzbIsFiniteVec4(m[1]) && arHzbIsFiniteVec4(m[2]) &&
           arHzbIsFiniteVec4(m[3]);
}

// Conservative 8-corner AABB frustum visibility test matching gbuffer/depth_prepass transform order.
bool arHzbFrustumVisible(mat4 viewProj, InstanceGpu item) {
    bvec3 outsideMin = bvec3(true);
    bvec3 outsideMax = bvec3(true);
    for (uint corner = 0u; corner < 8u; ++corner) {
        vec3 p = mix(
            item.boundsMin.xyz,
            item.boundsMax.xyz,
            vec3(float(corner & 1u), float((corner >> 1u) & 1u), float((corner >> 2u) & 1u)));
        vec4 worldPos = item.modelMatrix * vec4(p, 1.0);
        vec4 clip = viewProj * worldPos;
        outsideMin = bvec3(
            outsideMin.x && clip.x < -clip.w,
            outsideMin.y && clip.y < -clip.w,
            outsideMin.z && clip.z < 0.0);
        outsideMax = bvec3(
            outsideMax.x && clip.x > clip.w,
            outsideMax.y && clip.y > clip.w,
            outsideMax.z && clip.z > clip.w);
    }
    return !(any(outsideMin) || any(outsideMax));
}

// Overflow-safe exact floor(coord * dstSize / srcSize) for step-by-step mip promotion.
uint arHzbPromoteCoordDown(uint coord, uint srcSize, uint dstSize) {
    uint q = coord / srcSize;
    uint r = coord - q * srcSize;
    uint mapped = q * dstSize + (r * dstSize) / srcSize;
    return min(mapped, dstSize - 1u);
}

// Conservative Reverse-Z HZB AABB occlusion evaluation.
// Guarantee: never culls a visible instance (any ambiguity returns visibility = 1).
HzbOcclusionResultGpu arEvaluateHzbOcclusion(
    InstanceGpu item,
    FrameGpu frame,
    uint hzbSlot,
    uint fullWidth,
    uint fullHeight,
    uint mipCount,
    uint rectGuardPixels,
    float depthBias,
    bool flippedY) {
    HzbOcclusionResultGpu res;
    res.projectedRectPx = vec4(0.0);
    res.nearestDepth = 1.0;
    res.furthestDepth = 0.0;
    res.selectedMip = 0u;
    res.visibility = 1u;
    res.rejectReason = kHzbReasonInvalidInstance;
    res.coveredTexelCount = 0u;
    res.pad0 = 0u;
    res.pad1 = 0u;
    res.texelBounds = uvec4(0u);

    if (fullWidth == 0u || fullHeight == 0u || mipCount == 0u) {
        return res;
    }

    if (!arHzbIsFiniteVec3(item.boundsMin.xyz) || !arHzbIsFiniteVec3(item.boundsMax.xyz) ||
        any(greaterThan(item.boundsMin.xyz, item.boundsMax.xyz)) ||
        !arHzbIsFiniteMat4(item.modelMatrix) || !arHzbIsFiniteMat4(frame.viewProj)) {
        return res;
    }

    vec2 minUv = vec2(1e30);
    vec2 maxUv = vec2(-1e30);
    float nearestDepth = 0.0;
    float maxWorldAbs = 0.0;
    float minClipW = 1e30;
    bool hasNearOrBehind = false;
    bool hasFarOrInvalid = false;

    // Match exact vertex shader evaluation order: frame.viewProj * (item.modelMatrix * vec4(p, 1.0))
    // so FP32 rounding cannot diverge from DepthPrepass / GBuffer at large world translations.
    for (uint corner = 0u; corner < 8u; ++corner) {
        vec3 localPos = mix(
            item.boundsMin.xyz,
            item.boundsMax.xyz,
            vec3(float(corner & 1u), float((corner >> 1u) & 1u), float((corner >> 2u) & 1u)));
        vec4 worldPos = item.modelMatrix * vec4(localPos, 1.0);
        if (!arHzbIsFiniteVec4(worldPos)) {
            hasFarOrInvalid = true;
            continue;
        }
        maxWorldAbs = max(
            maxWorldAbs, max(abs(worldPos.x), max(abs(worldPos.y), abs(worldPos.z))));
        vec4 clip = frame.viewProj * worldPos;
        if (!arHzbIsFiniteVec4(clip)) {
            hasFarOrInvalid = true;
            continue;
        }
        if (clip.w <= 1e-6) {
            hasNearOrBehind = true;
            continue;
        }
        minClipW = min(minClipW, clip.w);
        float invW = 1.0 / clip.w;
        float ndcX = clip.x * invW;
        float ndcY = clip.y * invW;
        float ndcZ = clip.z * invW;
        if (!arHzbIsFiniteFloat(ndcX) || !arHzbIsFiniteFloat(ndcY) || !arHzbIsFiniteFloat(ndcZ)) {
            hasFarOrInvalid = true;
            continue;
        }
        if (ndcZ >= 1.0) {
            hasNearOrBehind = true;
            continue;
        }
        if (ndcZ <= 0.0) {
            hasFarOrInvalid = true;
            continue;
        }
        float u = 0.5 + 0.5 * ndcX;
        float v = flippedY ? (0.5 - 0.5 * ndcY) : (0.5 + 0.5 * ndcY);
        minUv = min(minUv, vec2(u, v));
        maxUv = max(maxUv, vec2(u, v));
        nearestDepth = max(nearestDepth, ndcZ);
    }

    if (hasNearOrBehind) {
        res.nearestDepth = 1.0;
        res.rejectReason = kHzbReasonNearClipOrBehind;
        return res;
    }
    if (hasFarOrInvalid || !(minUv.x <= maxUv.x) || !(minUv.y <= maxUv.y)) {
        res.nearestDepth = nearestDepth;
        res.rejectReason = kHzbReasonFarOrInvalidDepth;
        return res;
    }

    res.nearestDepth = nearestDepth;

    // Conservative FP32 precision guard for extreme world translations where ULP rounding in
    // world space divided by clip.w can shift rasterized triangle vertices relative to AABB corners.
    vec2 fullSizeF = vec2(float(fullWidth), float(fullHeight));
    int extraGuard = 0;
    if (maxWorldAbs > 65536.0) {
        float estPxErr =
            (maxWorldAbs * 2.5e-6 / max(minClipW, 1e-4)) * max(fullSizeF.x, fullSizeF.y);
        if (!arHzbIsFiniteFloat(estPxErr) || estPxErr > 16.0) {
            res.rejectReason = kHzbReasonFarOrInvalidDepth;
            return res;
        }
        extraGuard = int(ceil(estPxErr));
    }

    if (minUv.x < 0.0 || maxUv.x > 1.0 || minUv.y < 0.0 || maxUv.y > 1.0) {
        res.rejectReason = kHzbReasonPartialOffscreen;
        return res;
    }

    int guard = int(rectGuardPixels) + extraGuard;
    ivec2 rectMin = ivec2(floor(minUv * fullSizeF)) - ivec2(guard);
    ivec2 rectEnd = ivec2(ceil(maxUv * fullSizeF)) + ivec2(guard);
    rectEnd = max(rectEnd, rectMin + ivec2(1));
    rectMin = clamp(rectMin, ivec2(0), ivec2(int(fullWidth), int(fullHeight)));
    rectEnd = clamp(rectEnd, ivec2(0), ivec2(int(fullWidth), int(fullHeight)));
    if (rectMin.x >= int(fullWidth)) {
        rectMin.x = int(fullWidth) - 1;
        rectEnd.x = int(fullWidth);
    }
    if (rectMin.y >= int(fullHeight)) {
        rectMin.y = int(fullHeight) - 1;
        rectEnd.y = int(fullHeight);
    }

    if (rectMin.x >= rectEnd.x || rectMin.y >= rectEnd.y) {
        res.rejectReason = kHzbReasonEmptyOrDegenerateRect;
        return res;
    }

    res.projectedRectPx =
        vec4(float(rectMin.x), float(rectMin.y), float(rectEnd.x), float(rectEnd.y));

    uvec2 levelSize = uvec2(fullWidth, fullHeight);
    uvec2 first = uvec2(uint(rectMin.x), uint(rectMin.y));
    uvec2 last = uvec2(uint(rectEnd.x - 1), uint(rectEnd.y - 1));
    uint chosenMip = 0u;

    for (uint m = 0u; m < mipCount; ++m) {
        chosenMip = m;
        if ((last.x - first.x + 1u) <= 2u && (last.y - first.y + 1u) <= 2u) {
            break;
        }
        if (m + 1u >= mipCount) {
            break;
        }
        uvec2 nextSize = max(uvec2(1u), levelSize >> 1u);
        first.x = arHzbPromoteCoordDown(first.x, levelSize.x, nextSize.x);
        first.y = arHzbPromoteCoordDown(first.y, levelSize.y, nextSize.y);
        last.x = arHzbPromoteCoordDown(last.x, levelSize.x, nextSize.x);
        last.y = arHzbPromoteCoordDown(last.y, levelSize.y, nextSize.y);
        levelSize = nextSize;
    }

    float furthest = 1.0;
    uint coveredCount = 0u;
    for (uint ty = first.y; ty <= last.y; ++ty) {
        for (uint tx = first.x; tx <= last.x; ++tx) {
            float sampleZ = arFetch2D(hzbSlot, ivec2(tx, ty), int(chosenMip)).r;
            if (!arHzbIsFiniteFloat(sampleZ) || sampleZ < 0.0) {
                sampleZ = 0.0;
            }
            furthest = min(furthest, sampleZ);
            ++coveredCount;
        }
    }

    res.selectedMip = chosenMip;
    res.furthestDepth = furthest;
    res.coveredTexelCount = coveredCount;
    res.texelBounds = uvec4(first.x, first.y, last.x, last.y);

    float bias = (arHzbIsFiniteFloat(depthBias) && depthBias > 0.0) ? depthBias : 0.0;
    if (furthest <= 0.0) {
        res.visibility = 1u;
        res.rejectReason = kHzbReasonBackground;
    } else if (nearestDepth + bias < furthest) {
        res.visibility = 0u;
        res.rejectReason = kHzbReasonOccluded;
    } else {
        res.visibility = 1u;
        res.rejectReason = kHzbReasonVisibleDepth;
    }

    return res;
}

#endif // AR_SHADERS_COMMON_HZB_QUERY_CORE_GLSL
