// Shared material UV transform, single-sample base color, and glTF 2.0 Alpha Mask cutout helpers.
// Reused across GBuffer, Alpha-Mask Shadow, and future Forward / Depth passes without double sampling.
#ifndef AR_SHADERS_COMMON_MATERIAL_ALPHA_GLSL
#define AR_SHADERS_COMMON_MATERIAL_ALPHA_GLSL

#include "common/bindless_access.glsl"
#include "shared/MaterialGpu.h"

vec2 arMaterialSampleUv(MaterialGpu material, vec2 uv) {
    return uv * material.uvScaleOffset.xy + material.uvScaleOffset.zw;
}

// Samples baseColor texture once (hardware SRGB -> linear RGB, linear alpha) and multiplies by
// baseColorFactor. Returns linear RGB in .rgb and effective alpha in .a.
vec4 arSampleMaterialBaseColor(MaterialGpu material, vec2 sampleUv, uint samplerSlot) {
    vec4 baseTex = arSample2D(material.textureSlots0.x, samplerSlot, sampleUv);
    return baseTex * material.baseColorFactor;
}

// Single-source glTF 2.0 Alpha Mask rule:
//   alphaMode == MASK && alpha < alphaCutoff => discard (true)
//   alpha >= alphaCutoff                     => keep    (false)
//   alphaMode != MASK                        => keep    (false)
bool arShouldDiscardAlphaMask(MaterialGpu material, float alpha) {
    return material.flagsAndMeta.y == kAlphaModeMask && alpha < material.metallicRoughnessAoCutoff.w;
}

// Depth/Shadow helper: skips baseColor texture sampling when material is not MASK, otherwise
// evaluates the exact same UV transform, base-color alpha, and cutoff threshold as GBuffer.
bool arEvaluateAlphaMaskDiscard(MaterialGpu material, vec2 uv, uint samplerSlot) {
    if (material.flagsAndMeta.y != kAlphaModeMask) {
        return false;
    }
    vec2 sampleUv = arMaterialSampleUv(material, uv);
    float alpha = arSampleMaterialBaseColor(material, sampleUv, samplerSlot).a;
    return arShouldDiscardAlphaMask(material, alpha);
}

#endif // AR_SHADERS_COMMON_MATERIAL_ALPHA_GLSL
