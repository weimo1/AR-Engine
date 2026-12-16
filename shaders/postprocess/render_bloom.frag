#version 450
#include "common/bindless_access.glsl"
#include "shared/params/PostProcessParams.h"

layout(push_constant) uniform RenderBloomPush {
    RenderBloomPushParams params;
} pc;

layout(location = 0) out vec4 bloomOut;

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

vec3 sampleSrc(vec2 uv) {
    return max(arSample2D(pc.params.sourceSlot, pc.params.samplerSlot, uv).rgb, vec3(0.0));
}

void main() {
    vec2 invDst = 1.0 / max(vec2(float(pc.params.dstWidth), float(pc.params.dstHeight)), vec2(1.0));
    vec2 uv = gl_FragCoord.xy * invDst;

    if (pc.params.mode == 2u) {
        // 3x3 Tent filter upsample (combined via additive blending into the target mip).
        float x = pc.params.filterRadius * invDst.x;
        float y = pc.params.filterRadius * invDst.y;

        vec3 a = sampleSrc(uv + vec2(-x,  y));
        vec3 b = sampleSrc(uv + vec2( 0,  y));
        vec3 c = sampleSrc(uv + vec2( x,  y));
        vec3 d = sampleSrc(uv + vec2(-x,  0));
        vec3 e = sampleSrc(uv);
        vec3 f = sampleSrc(uv + vec2( x,  0));
        vec3 g = sampleSrc(uv + vec2(-x, -y));
        vec3 h = sampleSrc(uv + vec2( 0, -y));
        vec3 i = sampleSrc(uv + vec2( x, -y));

        vec3 tent = e * 4.0 + (b + d + f + h) * 2.0 + (a + c + g + i);
        bloomOut = vec4(tent * (1.0 / 16.0), 1.0);
        return;
    }

    // Jimenez 2014 13-tap downsample (in source texel coordinates, 0.5 * invDst = 1 src texel).
    vec2 texel = 0.5 * invDst;
    float x = texel.x;
    float y = texel.y;

    vec3 a = sampleSrc(uv + vec2(-2.0 * x,  2.0 * y));
    vec3 b = sampleSrc(uv + vec2( 0.0,      2.0 * y));
    vec3 c = sampleSrc(uv + vec2( 2.0 * x,  2.0 * y));
    vec3 d = sampleSrc(uv + vec2(-2.0 * x,  0.0));
    vec3 e = sampleSrc(uv);
    vec3 f = sampleSrc(uv + vec2( 2.0 * x,  0.0));
    vec3 g = sampleSrc(uv + vec2(-2.0 * x, -2.0 * y));
    vec3 h = sampleSrc(uv + vec2( 0.0,     -2.0 * y));
    vec3 i = sampleSrc(uv + vec2( 2.0 * x, -2.0 * y));

    vec3 j = sampleSrc(uv + vec2(-x,  y));
    vec3 k = sampleSrc(uv + vec2( x,  y));
    vec3 l = sampleSrc(uv + vec2(-x, -y));
    vec3 m = sampleSrc(uv + vec2( x, -y));

    vec3 result;
    if (pc.params.mode == 0u) {
        // Prefilter mip 0: Karis average across 5 quad groups to suppress specular fireflies.
        vec3 g0 = (a + b + d + e) * 0.25;
        vec3 g1 = (b + c + e + f) * 0.25;
        vec3 g2 = (d + e + g + h) * 0.25;
        vec3 g3 = (e + f + h + i) * 0.25;
        vec3 g4 = (j + k + l + m) * 0.25;

        g0 = softThreshold(g0, pc.params.threshold, pc.params.knee);
        g1 = softThreshold(g1, pc.params.threshold, pc.params.knee);
        g2 = softThreshold(g2, pc.params.threshold, pc.params.knee);
        g3 = softThreshold(g3, pc.params.threshold, pc.params.knee);
        g4 = softThreshold(g4, pc.params.threshold, pc.params.knee);

        float w0 = karisWeight(g0) * 0.125;
        float w1 = karisWeight(g1) * 0.125;
        float w2 = karisWeight(g2) * 0.125;
        float w3 = karisWeight(g3) * 0.125;
        float w4 = karisWeight(g4) * 0.500;
        result = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4) / max(w0 + w1 + w2 + w3 + w4, 1e-5);
    } else {
        result = e * 0.125;
        result += (a + c + g + i) * 0.03125;
        result += (b + d + f + h) * 0.0625;
        result += (j + k + l + m) * 0.125;
    }

    bloomOut = vec4(max(result, vec3(0.0)), 1.0);
}
