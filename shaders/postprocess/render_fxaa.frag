#version 450
// FxaaPass.cpp / FxaaPass -> Output target (LDR FXAA 3.11 edge antialiasing, overwrite)
// Textures: sourceSlot (LDR tonemapped input), samplerSlot (LinearClamp)
#include "common/bindless_access.glsl"
#include "shared/params/PostProcessParams.h"

layout(push_constant) uniform RenderFxaaPush {
    RenderFxaaPushParams params;
} pc;

layout(location = 0) out vec4 fxaaOut;

float fxaaLuma(vec3 rgb) {
    // Perceptual gamma-space luma proxy (green-weighted Rec.709).
    // sRGB-format inputs are hardware-decoded to linear on sample (apply sqrt proxy);
    // UNORM inputs are already sRGB-encoded by DisplayPass (avoid double gamma).
    vec3 c = clamp(rgb, 0.0, 1.0);
    vec3 g = (pc.params.inputIsLinear != 0u) ? sqrt(c) : c;
    return dot(g, vec3(0.299, 0.587, 0.114));
}

vec3 sampleColor(vec2 uv) {
    return arSample2D(pc.params.sourceSlot, pc.params.samplerSlot, uv).rgb;
}

void main() {
    vec2 invSize = 1.0 / max(vec2(float(pc.params.outputWidth), float(pc.params.outputHeight)), vec2(1.0));
    vec2 uv = gl_FragCoord.xy * invSize;

    vec3 rgbM = sampleColor(uv);
    float lumaM = fxaaLuma(rgbM);
    float lumaN = fxaaLuma(sampleColor(uv + vec2(0.0, -invSize.y)));
    float lumaS = fxaaLuma(sampleColor(uv + vec2(0.0,  invSize.y)));
    float lumaW = fxaaLuma(sampleColor(uv + vec2(-invSize.x, 0.0)));
    float lumaE = fxaaLuma(sampleColor(uv + vec2( invSize.x, 0.0)));

    float lumaMin = min(lumaM, min(min(lumaN, lumaS), min(lumaW, lumaE)));
    float lumaMax = max(lumaM, max(max(lumaN, lumaS), max(lumaW, lumaE)));
    float lumaRange = lumaMax - lumaMin;

    // Guard against lumaRange == 0 (including legal zero contrast/relative thresholds on flat
    // regions) so abs(subpixelAvg - lumaM) / lumaRange never divides 0/0 into NaN.
    if (lumaRange <= 1e-6 ||
        lumaRange < max(pc.params.contrastThreshold, lumaMax * pc.params.relativeThreshold)) {
        fxaaOut = vec4(rgbM, 1.0);
        return;
    }

    float lumaNW = fxaaLuma(sampleColor(uv + vec2(-invSize.x, -invSize.y)));
    float lumaNE = fxaaLuma(sampleColor(uv + vec2( invSize.x, -invSize.y)));
    float lumaSW = fxaaLuma(sampleColor(uv + vec2(-invSize.x,  invSize.y)));
    float lumaSE = fxaaLuma(sampleColor(uv + vec2( invSize.x,  invSize.y)));

    float lumaNS = lumaN + lumaS;
    float lumaWE = lumaW + lumaE;
    float subpixelAvg = (2.0 * (lumaNS + lumaWE) + (lumaNW + lumaNE + lumaSW + lumaSE)) * (1.0 / 12.0);
    float subpixelFactor = clamp(abs(subpixelAvg - lumaM) / lumaRange, 0.0, 1.0);
    float subpixelBlend = smoothstep(0.0, 1.0, subpixelFactor);
    subpixelBlend = subpixelBlend * subpixelBlend * pc.params.subpixelQuality;

    float edgeHorz = abs(-2.0 * lumaW + lumaNW + lumaSW) +
                     abs(-2.0 * lumaM + lumaN + lumaS) * 2.0 +
                     abs(-2.0 * lumaE + lumaNE + lumaSE);
    float edgeVert = abs(-2.0 * lumaN + lumaNW + lumaNE) +
                     abs(-2.0 * lumaM + lumaW + lumaE) * 2.0 +
                     abs(-2.0 * lumaS + lumaSW + lumaSE);
    bool isHorizontal = (edgeHorz >= edgeVert);

    float luma1 = isHorizontal ? lumaN : lumaW;
    float luma2 = isHorizontal ? lumaS : lumaE;
    float grad1 = abs(luma1 - lumaM);
    float grad2 = abs(luma2 - lumaM);
    float stepLength = isHorizontal ? invSize.y : invSize.x;
    float lumaLocalAvg = 0.5 * (lumaM + (grad1 >= grad2 ? luma1 : luma2));
    if (grad1 >= grad2) {
        stepLength = -stepLength;
    }

    vec2 currentUv = uv;
    vec2 edgeDir;
    if (isHorizontal) {
        currentUv.y += stepLength * 0.5;
        edgeDir = vec2(invSize.x, 0.0);
    } else {
        currentUv.x += stepLength * 0.5;
        edgeDir = vec2(0.0, invSize.y);
    }

    float gradScaled = 0.25 * max(grad1, grad2);
    vec2 uv1 = currentUv - edgeDir;
    vec2 uv2 = currentUv + edgeDir;
    float end1 = fxaaLuma(sampleColor(uv1)) - lumaLocalAvg;
    float end2 = fxaaLuma(sampleColor(uv2)) - lumaLocalAvg;
    bool reached1 = abs(end1) >= gradScaled;
    bool reached2 = abs(end2) >= gradScaled;

    const float kSteps[4] = float[4](1.5, 2.0, 2.0, 4.0);
    for (int s = 0; s < 4 && !(reached1 && reached2); ++s) {
        if (!reached1) {
            uv1 -= edgeDir * kSteps[s];
            end1 = fxaaLuma(sampleColor(uv1)) - lumaLocalAvg;
            reached1 = abs(end1) >= gradScaled;
        }
        if (!reached2) {
            uv2 += edgeDir * kSteps[s];
            end2 = fxaaLuma(sampleColor(uv2)) - lumaLocalAvg;
            reached2 = abs(end2) >= gradScaled;
        }
    }

    float dist1 = isHorizontal ? (uv.x - uv1.x) : (uv.y - uv1.y);
    float dist2 = isHorizontal ? (uv2.x - uv.x) : (uv2.y - uv.y);
    bool closer1 = dist1 < dist2;
    float distMin = min(dist1, dist2);
    float span = max(dist1 + dist2, 1e-5);
    bool goodSpan = ((closer1 ? end1 : end2) < 0.0) != (lumaM < lumaLocalAvg);
    float edgeBlend = goodSpan ? (0.5 - distMin / span) : 0.0;
    float finalBlend = max(edgeBlend, subpixelBlend);

    vec2 finalUv = uv;
    if (isHorizontal) {
        finalUv.y += finalBlend * stepLength;
    } else {
        finalUv.x += finalBlend * stepLength;
    }
    fxaaOut = vec4(sampleColor(finalUv), 1.0);
}
