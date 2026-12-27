#ifndef AR_COMMON_TEMPORAL_HISTORY_GLSL
#define AR_COMMON_TEMPORAL_HISTORY_GLSL

// Previous linear depth is shared by TAA and temporal GTAO. Validate the footprint
// of the actual color/visibility filter, never a depth unrelated to that sample.
#include "common/bindless_access.glsl"

// Motion is previous minus current on the unjittered grid. AO and reference
// depth are raster samples. Fixed-grid HDR must never use this offset.
vec2 previousRasterUv(vec2 previousFixedUv, vec2 previousJitterPx, vec2 invSize) {
    return previousFixedUv + previousJitterPx * invSize;
}

bool matchesSurface(float z, float expected, float tolerance, bool sky) {
    return sky ? z == 0.0 : (z > 0.0 && abs(z - expected) <= tolerance);
}

float historyDepth(uint depthSlot, ivec2 pixel, ivec2 maxPx) {
    return arFetch2D(depthSlot, clamp(pixel, ivec2(0), maxPx), 0).r;
}

// The first four offsets cover bilinear interpolation. The remaining eight
// complete the cross sampled by the five bilinear Catmull-Rom taps.
bool historyRingMatches(
    uint depthSlot, ivec2 base, ivec2 nearest, ivec2 maxPx, float expected, float tolerance, bool sky, bool outer) {
    const ivec2 offsets[12] = ivec2[12](
        ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1),
        ivec2(-1, 0), ivec2(-1, 1), ivec2(2, 0), ivec2(2, 1),
        ivec2(0, -1), ivec2(1, -1), ivec2(0, 2), ivec2(1, 2));
    for (int i = outer ? 4 : 0; i < (outer ? 12 : 4); ++i) {
        ivec2 tap = base + offsets[i];
        if (tap != nearest && !matchesSurface(historyDepth(depthSlot, tap, maxPx), expected, tolerance, sky)) {
            return false;
        }
    }
    return true;
}

struct HistoryFootprint {
    ivec2 nearest;
    float depthDiff;
    bool accepted;
    bool bilinear;
    bool cubic;
};

// uv must be clamped to the first/last texel centers before entering this function.
HistoryFootprint validateHistoryFootprint(
    uint depthSlot, vec2 uv, ivec2 extent, float expected, float tolerance, bool sky, bool cubic) {
    ivec2 maxPx = extent - 1;
    vec2 pos = uv * vec2(extent) - 0.5;
    ivec2 nearest = clamp(ivec2(floor(pos + 0.5)), ivec2(0), maxPx);
    float z = historyDepth(depthSlot, nearest, maxPx);
    bool accepted = matchesSurface(z, expected, tolerance, sky);
    HistoryFootprint result = HistoryFootprint(nearest, abs(z - expected), accepted, false, false);
    if (!accepted || all(lessThan(abs(pos - vec2(nearest)), vec2(1e-5)))) {
        return result;
    }

    ivec2 base = ivec2(floor(pos));
    result.bilinear = historyRingMatches(
        depthSlot, base, nearest, maxPx, expected, tolerance, sky, false);
    result.cubic = cubic && result.bilinear && historyRingMatches(
        depthSlot, base, nearest, maxPx, expected, tolerance, sky, true);
    return result;
}

#endif
