// Shared pure-math helpers for Native Resolution TAA (TA-04..TA-08).
// Kept separate from pass scheduling so color-space transforms, Karis luminance weighting,
// 5-tap Catmull-Rom anti-ringing history sampling, AABB clipping, and sky rotation reprojection
// have a single readable source of truth.
#ifndef AR_SHADERS_COMMON_TAA_CORE_GLSL
#define AR_SHADERS_COMMON_TAA_CORE_GLSL

const float kArTaaMaxHalfFloat = 65504.0;

bool arTaaFinite(float x) {
    return !isnan(x) && !isinf(x);
}

bool arTaaFiniteVec2(vec2 v) {
    return arTaaFinite(v.x) && arTaaFinite(v.y);
}

vec3 arTaaSanitizeHdr(vec3 c) {
    bvec3 bad = bvec3(!arTaaFinite(c.r), !arTaaFinite(c.g), !arTaaFinite(c.b));
    vec3 safe = mix(c, vec3(0.0), bad);
    return clamp(safe, vec3(0.0), vec3(kArTaaMaxHalfFloat));
}

float arTaaLuminance(vec3 rgb) {
    return max(dot(rgb, vec3(0.2126, 0.7152, 0.0722)), 0.0);
}

// Karis (SIGGRAPH 2014) reversible HDR tone weight:
// Compresses high-luminance spikes before spatial/temporal filtering so bright specular highlights
// cannot dominate neighborhood variance or cause firefly flicker, then cleanly inverts back to
// linear HDR without clamping to SDR.
vec3 arTaaKarisCompress(vec3 rgb) {
    float luma = arTaaLuminance(rgb);
    return rgb / (1.0 + luma);
}

vec3 arTaaKarisDecompress(vec3 weighted) {
    float luma = arTaaLuminance(weighted);
    // The brightest valid neutral FP16 input still has a denominator of 1/65505.
    const float minDenominator = 1.0 / (1.0 + kArTaaMaxHalfFloat);
    return arTaaSanitizeHdr(weighted / max(1.0 - luma, minDenominator));
}

// Reversible YCoCg color transform (Karis 2014 / Playdead INSIDE 2016).
// Preserves negative Co/Cg chroma cleanly without premature clipping.
vec3 arRgbToYcocg(vec3 rgb) {
    float y  =  0.25 * rgb.r + 0.50 * rgb.g + 0.25 * rgb.b;
    float co =  0.50 * rgb.r                - 0.50 * rgb.b;
    float cg = -0.25 * rgb.r + 0.50 * rgb.g - 0.25 * rgb.b;
    return vec3(y, co, cg);
}

vec3 arYcocgToRgb(vec3 ycocg) {
    float tmp = ycocg.x - ycocg.z;
    float r = tmp + ycocg.y;
    float g = ycocg.x + ycocg.z;
    float b = tmp - ycocg.y;
    return vec3(r, g, b);
}

// Ray-to-AABB clipping from neighborhood center toward history (Playdead INSIDE GDC 2016).
// Guards zero-extent axes (flat / constant regions) against 0/0 NaN.
vec3 arClipHistoryToAabb(vec3 history, vec3 boxMin, vec3 boxMax) {
    vec3 center = 0.5 * (boxMin + boxMax);
    vec3 extents = max(0.5 * (boxMax - boxMin), vec3(1e-6));
    vec3 offset = history - center;
    vec3 units = abs(offset) / extents;
    float maxUnit = max(units.x, max(units.y, units.z));
    if (maxUnit > 1.0) {
        return center + offset / maxUnit;
    }
    return history;
}

// 5-tap Catmull-Rom bicubic history filter (Jimenez 2016 / Unity URP TemporalAA.hlsl) with
// 5-tap min/max anti-ringing clamp to suppress negative-lobe dark halos on high-contrast edges.
// Note: corrects the tap-3 vertical coordinate (tc3.x, tc12.y) so weights match sample positions.
vec3 arSampleHistoryCatmullRom5Tap(
    uint texSlot, uint samplerSlot, vec2 uv, vec2 texSize, vec2 invTexSize) {
    vec2 samplePos = uv * texSize;
    vec2 tc1 = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - tc1;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;

    // Standard Catmull-Rom (c = 0.5)
    vec2 w0 = f2 - 0.5 * (f3 + f);
    vec2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
    vec2 w3 = 0.5 * (f3 - f2);
    vec2 w2 = 1.0 - w0 - w1 - w3;

    vec2 w12 = w1 + w2;
    vec2 safeW12 = max(w12, vec2(1e-5));
    vec2 tc0 = clamp((tc1 - 1.0) * invTexSize, 0.5 * invTexSize, 1.0 - 0.5 * invTexSize);
    vec2 tc3 = clamp((tc1 + 2.0) * invTexSize, 0.5 * invTexSize, 1.0 - 0.5 * invTexSize);
    vec2 tc12 = clamp((tc1 + w2 / safeW12) * invTexSize, 0.5 * invTexSize, 1.0 - 0.5 * invTexSize);

    vec3 s0 = arTaaSanitizeHdr(arSample2D(texSlot, samplerSlot, vec2(tc12.x, tc0.y)).rgb);
    vec3 s1 = arTaaSanitizeHdr(arSample2D(texSlot, samplerSlot, vec2(tc0.x, tc12.y)).rgb);
    vec3 s2 = arTaaSanitizeHdr(arSample2D(texSlot, samplerSlot, vec2(tc12.x, tc12.y)).rgb);
    vec3 s3 = arTaaSanitizeHdr(arSample2D(texSlot, samplerSlot, vec2(tc3.x, tc12.y)).rgb);
    vec3 s4 = arTaaSanitizeHdr(arSample2D(texSlot, samplerSlot, vec2(tc12.x, tc3.y)).rgb);

    float cw0 = w12.x * w0.y;
    float cw1 = w0.x * w12.y;
    float cw2 = w12.x * w12.y;
    float cw3 = w3.x * w12.y;
    float cw4 = w12.x * w3.y;

    vec3 minTap = min(min(min(min(s0, s1), s2), s3), s4);
    vec3 maxTap = max(max(max(max(s0, s1), s2), s3), s4);

    float weightSum = cw0 + cw1 + cw2 + cw3 + cw4;
    vec3 filtered = (s0 * cw0 + s1 * cw1 + s2 * cw2 + s3 * cw3 + s4 * cw4) / max(weightSum, 1e-5);
    return arTaaSanitizeHdr(clamp(filtered, minTap, maxTap));
}

// Pure-rotation infinite-sky reprojection (TA-08):
// Uses `skyReproject` (constructed without camera translation) so pure camera translation produces
// exact zero sky velocity while camera rotation reprojects the distant sky smoothly.
bool arReconstructSkyMotionUv(mat4 skyReproject, vec2 outputUv, out vec2 outMotionUv) {
    vec2 curNdc = vec2(outputUv.x * 2.0 - 1.0, 1.0 - outputUv.y * 2.0);
    vec4 prevClip = skyReproject * vec4(curNdc, 0.5, 1.0);
    if (!arTaaFinite(prevClip.w) || prevClip.w <= 1e-6) {
        outMotionUv = vec2(0.0);
        return false;
    }
    vec2 prevNdc = prevClip.xy / prevClip.w;
    vec2 prevUv = vec2(0.5 + 0.5 * prevNdc.x, 0.5 - 0.5 * prevNdc.y);
    if (!arTaaFiniteVec2(prevUv)) {
        outMotionUv = vec2(0.0);
        return false;
    }
    outMotionUv = prevUv - outputUv;
    return arTaaFiniteVec2(outMotionUv);
}

vec3 arTaaHeatColor(float t) {
    float x = clamp(t, 0.0, 1.0);
    if (x < 0.25) {
        return mix(vec3(0.0, 0.03, 0.14), vec3(0.0, 0.55, 0.88), x * 4.0);
    }
    if (x < 0.50) {
        return mix(vec3(0.0, 0.55, 0.88), vec3(0.10, 0.86, 0.28), (x - 0.25) * 4.0);
    }
    if (x < 0.75) {
        return mix(vec3(0.10, 0.86, 0.28), vec3(0.96, 0.86, 0.12), (x - 0.50) * 4.0);
    }
    return mix(vec3(0.96, 0.86, 0.12), vec3(0.98, 0.14, 0.08), (x - 0.75) * 4.0);
}

#endif // AR_SHADERS_COMMON_TAA_CORE_GLSL
