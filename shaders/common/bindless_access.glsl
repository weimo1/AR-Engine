// Shared Global Bindless Set 0 declarations & sampling helpers for GLSL 450 (Set 1.3 & Heap 1.4).
#ifndef AR_SHADERS_COMMON_BINDLESS_ACCESS_GLSL
#define AR_SHADERS_COMMON_BINDLESS_ACCESS_GLSL

#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D gBindlessTex2D[];
layout(set = 0, binding = 0) uniform texture2DArray gBindlessTex2DArray[];
layout(set = 0, binding = 0) uniform textureCube gBindlessTexCube[];
layout(set = 0, binding = 4) uniform sampler gBindlessSamplers[];
layout(set = 0, binding = 4) uniform samplerShadow gBindlessShadowSamplers[];

vec4 arSample2D(uint texSlot, uint samplerSlot, vec2 uv) {
    return texture(
        sampler2D(
            gBindlessTex2D[nonuniformEXT(texSlot)],
            gBindlessSamplers[nonuniformEXT(samplerSlot)]),
        uv);
}

vec4 arSample2DLod(uint texSlot, uint samplerSlot, vec2 uv, float lod) {
    return textureLod(
        sampler2D(
            gBindlessTex2D[nonuniformEXT(texSlot)],
            gBindlessSamplers[nonuniformEXT(samplerSlot)]),
        uv,
        lod);
}

vec4 arSampleCubeLod(uint cubeSlot, uint samplerSlot, vec3 dir, float lod) {
    return textureLod(
        samplerCube(
            gBindlessTexCube[nonuniformEXT(cubeSlot)],
            gBindlessSamplers[nonuniformEXT(samplerSlot)]),
        dir,
        lod);
}

float arSampleShadow2D(uint depthSlot, uint compareSamplerSlot, vec2 uv, float refDepth) {
    return texture(
        sampler2DShadow(
            gBindlessTex2D[nonuniformEXT(depthSlot)],
            gBindlessShadowSamplers[nonuniformEXT(compareSamplerSlot)]),
        vec3(uv, refDepth));
}

float arSampleShadow2DArray(
    uint depthArraySlot, uint compareSamplerSlot, vec2 uv, float layer, float refDepth) {
    return texture(
        sampler2DArrayShadow(
            gBindlessTex2DArray[nonuniformEXT(depthArraySlot)],
            gBindlessShadowSamplers[nonuniformEXT(compareSamplerSlot)]),
        vec4(uv, layer, refDepth));
}

ivec3 arTexSize2DArray(uint texArraySlot, int lod) {
    return textureSize(gBindlessTex2DArray[nonuniformEXT(texArraySlot)], lod);
}

vec4 arFetch2D(uint texSlot, ivec2 pixel, int lod) {
    return texelFetch(gBindlessTex2D[nonuniformEXT(texSlot)], pixel, lod);
}

ivec2 arTexSize2D(uint texSlot, int lod) {
    return textureSize(gBindlessTex2D[nonuniformEXT(texSlot)], lod);
}

#endif // AR_SHADERS_COMMON_BINDLESS_ACCESS_GLSL
