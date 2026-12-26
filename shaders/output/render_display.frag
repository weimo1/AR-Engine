#version 450
// DisplayPass.cpp / DisplayPass -> DisplayLdr or Swapchain (Clear, ToneMap + sRGB or DebugView)
// Textures (bound selectively per DebugViewMode to preserve RenderGraph dead-pass culling):
//   - sourceImageSlot : active color/shadow channel for the selected viewMode
//   - depthImageSlot  : main Reverse-Z depth (when viewMode reads depth or masks sky)
//   - bloomImageSlot  : Bloom mip 0 (active only when Final + bloomIntensity > 0)
// Sampler: samplerSlot (LinearClamp)
#include "common/bindless_access.glsl"
#include "shared/params/OutputParams.h"

layout(push_constant) uniform RenderDisplayPush {
    RenderDisplayPushParams params;
} pc;

layout(location = 0) out vec4 displayColor;

// Rows of the color transforms are passed as GLSL columns for row-vector multiplication.
const mat3 rec709ToAP1 = mat3(
    vec3(0.613097, 0.339523, 0.047379),
    vec3(0.070194, 0.916354, 0.013452),
    vec3(0.020616, 0.109570, 0.869815)
);
const mat3 ap1ToRec709 = mat3(
    vec3(1.705051, -0.621792, -0.083259),
    vec3(-0.130257, 1.140805, -0.010548),
    vec3(-0.024003, -0.128969, 1.152972)
);
const mat3 ap1ToAP0 = mat3(
    vec3(0.6954522414, 0.1406786965, 0.1638690622),
    vec3(0.0447945634, 0.8596711185, 0.0955343182),
    vec3(-0.0055258826, 0.0040252103, 1.0015006723)
);
const mat3 ap0ToAP1 = mat3(
    vec3(1.4514393161, -0.2365107469, -0.2149285693),
    vec3(-0.0765537734, 1.1762296998, -0.0996759264),
    vec3(0.0083161484, -0.0060324498, 0.9977163014)
);
const vec3 ap1Luminance = vec3(0.2722287168, 0.6740817658, 0.0536895174);

vec3 adjustFilmInput(vec3 ap0) {
    float maximum = max(max(ap0.r, ap0.g), ap0.b);
    float minimum = min(min(ap0.r, ap0.g), ap0.b);
    float saturation = (max(maximum, 1e-10) - max(minimum, 1e-10)) / max(maximum, 1e-2);
    vec3 difference = ap0 - ap0.gbr;
    float chroma = sqrt(dot(difference, difference) * 0.5);
    float luminanceProxy = (ap0.r + ap0.g + ap0.b + 1.75 * chroma) / 3.0;
    float sigmoidInput = (saturation - 0.4) / 0.2;
    float remaining = max(1.0 - abs(0.5 * sigmoidInput), 0.0);
    float gain = 0.025 * (1.0 + sign(sigmoidInput) * (1.0 - remaining * remaining));
    float glow = luminanceProxy <= (2.0 / 3.0) * 0.08
        ? gain
        : max(0.0, gain * (0.08 / luminanceProxy - 0.5));
    ap0 *= 1.0 + glow;

    if (saturation > 1e-6) {
        float hue = degrees(atan(2.0 * ap0.r - ap0.g - ap0.b, sqrt(3.0) * (ap0.g - ap0.b)));
        float weight = smoothstep(0.0, 1.0, 1.0 - abs(2.0 * hue / 135.0));
        ap0.r += weight * weight * saturation * (0.03 - ap0.r) * 0.18;
    }
    return ap0;
}

vec3 filmAces(vec3 rec709) {
    vec3 ap0 = adjustFilmInput(rec709 * rec709ToAP1 * ap1ToAP0);
    vec3 ap1 = max(vec3(0.0), ap0 * ap0ToAP1);
    ap1 = mix(vec3(dot(ap1, ap1Luminance)), ap1, 0.96);

    const float slope = 0.91;
    const float toe = 0.55;
    const float shoulder = 0.26;
    const float whiteClip = 0.04;
    const float toeScale = 1.0 - toe;
    const float shoulderScale = 1.0 + whiteClip - shoulder;
    const float toeRatio = 0.18 / toeScale - 1.0;
    const float toeMatch = log(0.18) / log(10.0) -
        0.5 * log((1.0 + toeRatio) / (1.0 - toeRatio)) * toeScale / slope;
    const float straightMatch = (1.0 - toe) / slope - toeMatch;
    const float shoulderMatch = shoulder / slope - straightMatch;

    vec3 logColor = log(max(ap1, vec3(1e-12))) / log(10.0);
    vec3 straight = slope * (logColor + straightMatch);
    vec3 low = 2.0 * toeScale / (1.0 + exp((-2.0 * slope / toeScale) * (logColor - toeMatch)));
    vec3 high = 1.0 + whiteClip -
        2.0 * shoulderScale / (1.0 + exp((2.0 * slope / shoulderScale) * (logColor - shoulderMatch)));
    low = mix(straight, low, lessThan(logColor, vec3(toeMatch)));
    high = mix(straight, high, greaterThan(logColor, vec3(shoulderMatch)));
    vec3 weight = smoothstep(min(toeMatch, shoulderMatch), max(toeMatch, shoulderMatch), logColor);
    vec3 tone = mix(low, high, weight);
    tone = mix(vec3(dot(tone, ap1Luminance)), tone, 0.93);
    return clamp(max(tone, vec3(0.0)) * ap1ToRec709, 0.0, 1.0);
}

vec3 toneMapAgX(vec3 color) {
    // AgX inset -> sigmoid contrast -> outset (Troy Sobotka / Blender 4 approximation).
    const mat3 agxInset = mat3(
        vec3(0.84247906, 0.04232824, 0.04237565),
        vec3(0.07843360, 0.87846864, 0.07843360),
        vec3(0.07922375, 0.07916613, 0.87914297)
    );
    const mat3 agxOutset = mat3(
        vec3( 1.19687900, -0.05289685, -0.05297163),
        vec3(-0.09802088,  1.15190313, -0.09804345),
        vec3(-0.09902974, -0.09896118,  1.15107367)
    );
    vec3 v = max(agxInset * max(color, vec3(0.0)), vec3(1e-10));
    v = clamp((log2(v) + 12.47393) / (4.026069 + 12.47393), 0.0, 1.0);
    vec3 v2 = v * v;
    vec3 v4 = v2 * v2;
    v = 15.5 * v4 * v2 - 40.14 * v4 * v + 31.96 * v4 - 6.868 * v2 * v + 0.4298 * v2 + 0.1191 * v - 0.00232;
    v = clamp(agxOutset * v, 0.0, 1.0);
    return pow(v, vec3(2.2));
}

vec3 toneMapReinhard(vec3 color) {
    vec3 c = max(color, vec3(0.0));
    return c / (vec3(1.0) + c);
}

vec3 toneMapNeutral(vec3 color) {
    // Khronos PBR Neutral tone mapper.
    vec3 c = max(color, vec3(0.0));
    const float startCompression = 0.8 - 0.04;
    const float desaturation = 0.15;
    float x = min(c.r, min(c.g, c.b));
    float offset = x < 0.08 ? x - 6.25 * x * x : 0.04;
    c -= offset;
    float peak = max(c.r, max(c.g, c.b));
    if (peak < startCompression) {
        return clamp(c, 0.0, 1.0);
    }
    const float d = 1.0 - startCompression;
    float newPeak = 1.0 - d * d / (peak + d - startCompression);
    c *= newPeak / peak;
    float g = 1.0 - 1.0 / (desaturation * (peak - newPeak) + 1.0);
    return clamp(mix(c, vec3(newPeak), g), 0.0, 1.0);
}

vec3 applyToneMap(vec3 linearHdr) {
    if (pc.params.toneMapMode == 1u) {
        return toneMapAgX(linearHdr);
    }
    if (pc.params.toneMapMode == 2u) {
        return toneMapReinhard(linearHdr);
    }
    if (pc.params.toneMapMode == 3u) {
        return toneMapNeutral(linearHdr);
    }
    return filmAces(linearHdr);
}

vec3 sanitizeLinearHdr(vec3 c, float maxFinite) {
    bvec3 nanMask = isnan(c);
    bvec3 infMask = isinf(c);
    vec3 safe = mix(c, vec3(0.0), nanMask);
    safe = mix(safe, mix(vec3(0.0), vec3(maxFinite), greaterThan(c, vec3(0.0))), infMask);
    return clamp(safe, vec3(0.0), vec3(maxFinite));
}

vec3 encodeOutput(vec3 linearRgb) {
    vec3 safe = mix(linearRgb, vec3(0.0), isnan(linearRgb));
    vec3 clamped = clamp(safe, 0.0, 1.0);
    if (pc.params.encodeSrgb != 0u) {
        return mix(
            1.055 * pow(clamped, vec3(1.0 / 2.4)) - 0.055,
            12.92 * clamped,
            lessThanEqual(clamped, vec3(0.0031308)));
    }
    return clamped;
}

void main() {
    ivec2 pixel = ivec2(gl_FragCoord.xy);
    displayColor = vec4(0.0, 0.0, 0.0, 1.0);

    if (pc.params.viewMode == 0u) {
        vec3 linearScene = sanitizeLinearHdr(arFetch2D(pc.params.sourceImageSlot, pixel, 0).rgb, 65504.0);
        if (pc.params.bloomImageSlot != 0u && pc.params.bloomIntensity > 0.0) {
            vec2 invSize = 1.0 / max(vec2(float(pc.params.outputWidth), float(pc.params.outputHeight)), vec2(1.0));
            vec3 bloom = sanitizeLinearHdr(
                arSample2D(pc.params.bloomImageSlot, pc.params.samplerSlot, gl_FragCoord.xy * invSize).rgb,
                65504.0);
            linearScene += bloom * pc.params.bloomIntensity;
        }
        if (all(equal(linearScene, vec3(0.0)))) {
            return;
        }
        vec3 exposed = sanitizeLinearHdr(linearScene * exp2(pc.params.exposureEV), 1e6);
        vec3 rgb = applyToneMap(exposed);
        displayColor.rgb = encodeOutput(rgb);
        return;
    }

    if (pc.params.viewMode == 5u) {
        vec2 outputSize = vec2(float(pc.params.outputWidth), float(pc.params.outputHeight));
        float side = min(outputSize.x, outputSize.y);
        vec2 origin = 0.5 * (outputSize - vec2(side));
        vec2 uv = (gl_FragCoord.xy - origin) / max(side, 1.0);
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
            displayColor.rgb = encodeOutput(vec3(0.015));
            return;
        }
        float sd = arSample2D(pc.params.sourceImageSlot, pc.params.samplerSlot, uv).r;
        float vis = sd >= 0.9999 ? 0.04 : clamp(1.0 - sd, 0.0, 1.0);
        displayColor.rgb = encodeOutput(vec3(vis));
        return;
    }

    // TA-04..08 encoded TAA diagnostic visualization (viewMode == 11u: direct sRGB-encoded output).
    if (pc.params.viewMode == 11u) {
        vec3 vis = sanitizeLinearHdr(arFetch2D(pc.params.sourceImageSlot, pixel, 0).rgb, 1.0);
        displayColor.rgb = encodeOutput(vis);
        return;
    }

    // TA-01 Temporal Motion Vector diagnostics (8 = Direction, 9 = Magnitude, 10 = Invalid).
    // gMotion.w encoding: 1.0 = Motion+History valid, 0.5 = Motion valid only (off-screen/clip),
    // 0.0 = Invalid (sky/first-frame/new/disoccluded).
    if (pc.params.viewMode >= 8u && pc.params.viewMode <= 10u) {
        vec4 motion = arFetch2D(pc.params.sourceImageSlot, pixel, 0);
        bool finiteMotion = !isnan(motion.x) && !isnan(motion.y) && !isnan(motion.w) &&
                            !isinf(motion.x) && !isinf(motion.y);
        bool motionValid = finiteMotion && motion.w >= 0.25;
        bool historyValid = finiteMotion && motion.w >= 0.75;
        if (pc.params.viewMode == 10u) {
            // Green = motion + history valid; Amber = motion valid but previous UV/Z out of bounds;
            // Magenta = invalid (sky/first-frame/new/behind-camera).
            vec3 c = historyValid ? vec3(0.08, 0.65, 0.22)
                                  : (motionValid ? vec3(0.95, 0.68, 0.08) : vec3(0.95, 0.08, 0.72));
            displayColor.rgb = encodeOutput(c);
            return;
        }
        if (!motionValid) {
            vec3 invalidColor = (pc.params.viewMode == 8u) ? vec3(0.28, 0.02, 0.24) : vec3(0.0);
            displayColor.rgb = encodeOutput(invalidColor);
            return;
        }
        vec2 motionPx =
            motion.xy * vec2(float(pc.params.outputWidth), float(pc.params.outputHeight));
        float mag = length(motionPx);
        if (pc.params.viewMode == 8u) {
            if (mag < 1e-4) {
                displayColor.rgb = encodeOutput(vec3(0.04));
                return;
            }
            float hue = fract(atan(motionPx.y, motionPx.x) / 6.28318530718 + 1.0);
            vec3 rgbHue = clamp(abs(mod(hue * 6.0 + vec3(0.0, 4.0, 2.0), 6.0) - 3.0) - 1.0, 0.0, 1.0);
            float strength = clamp(mag / 8.0, 0.20, 1.0);
            displayColor.rgb = encodeOutput(mix(vec3(0.05), rgbHue, strength));
            return;
        }
        // viewMode == 9u: Motion Magnitude heatmap (0..16 px -> dark blue -> cyan -> green -> yellow -> red).
        float t = clamp(mag / 16.0, 0.0, 1.0);
        vec3 heat;
        if (t < 0.25) {
            heat = mix(vec3(0.0, 0.03, 0.12), vec3(0.0, 0.55, 0.85), t * 4.0);
        } else if (t < 0.50) {
            heat = mix(vec3(0.0, 0.55, 0.85), vec3(0.10, 0.85, 0.25), (t - 0.25) * 4.0);
        } else if (t < 0.75) {
            heat = mix(vec3(0.10, 0.85, 0.25), vec3(0.95, 0.85, 0.10), (t - 0.50) * 4.0);
        } else {
            heat = mix(vec3(0.95, 0.85, 0.10), vec3(0.98, 0.15, 0.08), (t - 0.75) * 4.0);
        }
        displayColor.rgb = encodeOutput(heat);
        return;
    }

    float depth = arFetch2D(pc.params.depthImageSlot, pixel, 0).r;
    if (depth == 0.0) {
        return;
    }

    if (pc.params.viewMode == 1u) {
        vec3 baseColor = arFetch2D(pc.params.sourceImageSlot, pixel, 0).rgb;
        displayColor.rgb = encodeOutput(baseColor);
        return;
    }

    if (pc.params.viewMode == 2u) {
        vec3 storedNormal = arFetch2D(pc.params.sourceImageSlot, pixel, 0).xyz;
        float lenSq = dot(storedNormal, storedNormal);
        if (lenSq <= 1e-8) {
            return;
        }
        vec3 n = storedNormal * inversesqrt(lenSq);
        displayColor.rgb = encodeOutput(n * 0.5 + 0.5);
        return;
    }

    if (pc.params.viewMode == 3u) {
        vec2 mat = arFetch2D(pc.params.sourceImageSlot, pixel, 0).rg;
        displayColor.rgb = encodeOutput(vec3(mat.r, mat.g, 0.0));
        return;
    }

    if (pc.params.viewMode == 4u) {
        float nearP = max(pc.params.cameraNear, 1e-4);
        float farP = max(pc.params.cameraFar, nearP + 1e-3);
        float linearZ = (nearP * farP) / (nearP + depth * (farP - nearP));
        float t = clamp((linearZ - nearP) / (farP - nearP), 0.0, 1.0);
        float vis = 1.0 - pow(t, 0.35);
        displayColor.rgb = encodeOutput(vec3(vis));
        return;
    }

    if (pc.params.viewMode == 6u) {
        vec3 emissive = sanitizeLinearHdr(arFetch2D(pc.params.sourceImageSlot, pixel, 0).rgb, 65504.0);
        if (all(equal(emissive, vec3(0.0)))) {
            return;
        }
        vec3 exposed = sanitizeLinearHdr(emissive * exp2(pc.params.exposureEV), 1e6);
        displayColor.rgb = encodeOutput(filmAces(exposed));
        return;
    }

    if (pc.params.viewMode == 7u) {
        float ao = clamp(arFetch2D(pc.params.sourceImageSlot, pixel, 0).a, 0.0, 1.0);
        displayColor.rgb = encodeOutput(vec3(ao));
        return;
    }
}
