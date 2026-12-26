#version 450
// BloomPass.cpp / BloomDown.<mip> & BloomUp.<mip> -> PostProcess.BloomChain (RGBA16F)
// Variants (shaders.json variant_groups "bloom"):
//   - BLOOM_PREFILTER  : 13-tap Karis soft-threshold extract from full-res HDR -> mip 0 (overwrite)
//   - BLOOM_DOWNSAMPLE : 13-tap box/tent filter from mip - 1 -> mip (overwrite)
//   - BLOOM_UPSAMPLE   : 3x3 tent filter from coarse mip -> finer mip (Load + additive ONE/ONE)
// Textures: sourceSlot (HDR or previous mip), samplerSlot (LinearClamp)
#include "common/bindless_access.glsl"
#include "shared/params/PostProcessParams.h"

layout(push_constant) uniform RenderBloomPush {
    RenderBloomPushParams bloom;
};
layout(location = 0) out vec4 bloomOut;

#if (defined(BLOOM_PREFILTER) + defined(BLOOM_DOWNSAMPLE) + defined(BLOOM_UPSAMPLE)) != 1
#error Select exactly one Bloom stage
#endif

vec3 sanitizeHdr(vec3 c) {
    bvec3 nanMask = isnan(c);
    bvec3 infMask = isinf(c);
    vec3 safe = mix(c, vec3(0.0), nanMask);
    safe = mix(safe, mix(vec3(0.0), vec3(65504.0), greaterThan(c, vec3(0.0))), infMask);
    return clamp(safe, vec3(0.0), vec3(65504.0));
}

vec3 sampleSource(vec2 uv) {
    return sanitizeHdr(arSample2D(bloom.sourceSlot, bloom.samplerSlot, uv).rgb);
}

#ifdef BLOOM_PREFILTER
float luminance(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

float karisWeight(vec3 c) {
    return 1.0 / (1.0 + luminance(max(c, vec3(0.0))));
}

vec3 softThreshold(vec3 color, float threshold, float knee) {
    vec3 c = max(color, vec3(0.0));
    float br = max(c.r, max(c.g, c.b));
    float softKnee = max(threshold * knee, 1e-4);
    float rq = clamp(br - threshold + softKnee, 0.0, 2.0 * softKnee);
    rq = (rq * rq) / (4.0 * softKnee);
    float contrib = max(rq, br - threshold) / max(br, 1e-5);
    return c * contrib;
}

#endif

#ifndef BLOOM_UPSAMPLE
// The first reduction extracts highlights. Later reductions only spread their energy.
vec3 reduce13Tap(vec2 uv, vec2 invDst) {
    // Use exact source texel size so odd mip transitions (e.g. 135->67, 17->8) stay symmetric.
    vec2 texel = 1.0 / max(vec2(arTexSize2D(bloom.sourceSlot, 0)), vec2(1.0));
    float x = texel.x;
    float y = texel.y;

    vec3 a = sampleSource(uv + vec2(-2.0 * x,  2.0 * y));
    vec3 b = sampleSource(uv + vec2( 0.0,      2.0 * y));
    vec3 c = sampleSource(uv + vec2( 2.0 * x,  2.0 * y));
    vec3 d = sampleSource(uv + vec2(-2.0 * x,  0.0));
    vec3 e = sampleSource(uv);
    vec3 f = sampleSource(uv + vec2( 2.0 * x,  0.0));
    vec3 g = sampleSource(uv + vec2(-2.0 * x, -2.0 * y));
    vec3 h = sampleSource(uv + vec2( 0.0,     -2.0 * y));
    vec3 i = sampleSource(uv + vec2( 2.0 * x, -2.0 * y));

    vec3 j = sampleSource(uv + vec2(-x,  y));
    vec3 k = sampleSource(uv + vec2( x,  y));
    vec3 l = sampleSource(uv + vec2(-x, -y));
    vec3 m = sampleSource(uv + vec2( x, -y));

#ifdef BLOOM_PREFILTER
    // Karis weighting suppresses isolated hot pixels before they spread to coarser levels.
    vec3 g0 = (a + b + d + e) * 0.25;
    vec3 g1 = (b + c + e + f) * 0.25;
    vec3 g2 = (d + e + g + h) * 0.25;
    vec3 g3 = (e + f + h + i) * 0.25;
    vec3 g4 = (j + k + l + m) * 0.25;

    g0 = softThreshold(g0, bloom.threshold, bloom.knee);
    g1 = softThreshold(g1, bloom.threshold, bloom.knee);
    g2 = softThreshold(g2, bloom.threshold, bloom.knee);
    g3 = softThreshold(g3, bloom.threshold, bloom.knee);
    g4 = softThreshold(g4, bloom.threshold, bloom.knee);

    float w0 = karisWeight(g0) * 0.125;
    float w1 = karisWeight(g1) * 0.125;
    float w2 = karisWeight(g2) * 0.125;
    float w3 = karisWeight(g3) * 0.125;
    float w4 = karisWeight(g4) * 0.500;
    return (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-5);
#else
    vec3 result = e * 0.125;
    result += (a + c + g + i) * 0.03125;
    result += (b + d + f + h) * 0.0625;
    result += (j + k + l + m) * 0.125;
    return result;
#endif
}
#else
// Hardware additive blending combines this tent with the previous contents of the target.
vec3 upsampleTent(vec2 uv, vec2 invDst) {
    float x = bloom.filterRadius * invDst.x;
    float y = bloom.filterRadius * invDst.y;

    vec3 a = sampleSource(uv + vec2(-x,  y));
    vec3 b = sampleSource(uv + vec2( 0,  y));
    vec3 c = sampleSource(uv + vec2( x,  y));
    vec3 d = sampleSource(uv + vec2(-x,  0));
    vec3 e = sampleSource(uv);
    vec3 f = sampleSource(uv + vec2( x,  0));
    vec3 g = sampleSource(uv + vec2(-x, -y));
    vec3 h = sampleSource(uv + vec2( 0, -y));
    vec3 i = sampleSource(uv + vec2( x, -y));

    vec3 tent = e * 4.0 + (b + d + f + h) * 2.0 + (a + c + g + i);
    return tent * (1.0 / 16.0);
}
#endif

void main() {
    vec2 invDst = 1.0 / vec2(bloom.dstWidth, bloom.dstHeight);
    vec2 uv = gl_FragCoord.xy * invDst;
#ifdef BLOOM_UPSAMPLE
    bloomOut = vec4(sanitizeHdr(upsampleTent(uv, invDst)), 1.0);
#else
    bloomOut = vec4(sanitizeHdr(reduce13Tap(uv, invDst)), 1.0);
#endif
}
