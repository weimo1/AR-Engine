#version 450
// GBufferPass.cpp / GBuffer -> 4 MRT (BaseColor RGBA8, ViewNormal RGBA16F, Material RG8, EmissiveAo RGBA16F) + Reverse-Z D32 depth
// Variants (shaders.json variant_groups "gbuffer"):
//   - GBUFFER_VERTEX                       : PackedStaticVertex + InstanceGpu[] + FrameGpu -> clip pos & view-space normal/tangent
//   - GBUFFER_FRAGMENT                     : MaterialGpu[] + material textures (samplerSlot) -> 4 GBuffer color attachments + alpha-mask discard
//   - GBUFFER_VERTEX + GBUFFER_MOTION      : Also outputs perspective-correct unjittered current/previous clip pos & expected prev view depth
//   - GBUFFER_FRAGMENT + GBUFFER_MOTION    : Also writes attachment 4 gMotion (RGBA16F: motionU, motionV, expectedPrevViewDepth, validFlag)
// Vertex outputs (location 0..3 / 4..7) and fragment inputs stay co-located here.

#if (defined(GBUFFER_VERTEX) + defined(GBUFFER_FRAGMENT)) != 1
#error Select exactly one stage: GBUFFER_VERTEX or GBUFFER_FRAGMENT
#endif

#ifdef GBUFFER_VERTEX
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/FrameGpu.h"
#include "shared/InstanceGpu.h"
#include "shared/params/GeometryParams.h"
#ifdef GBUFFER_MOTION
#include "shared/TemporalGpu.h"
layout(push_constant) uniform Push {
    RenderGeometryMotionPushParams params;
} pc;
#else
layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
} pc;
#endif

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec3 normal;
layout(location = 3) in vec4 tangent;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 viewNormal;
layout(location = 2) flat out uint materialIndex;
layout(location = 3) out vec4 viewTangentAndSign;
#ifdef GBUFFER_MOTION
layout(location = 4) out vec4 curUnjitteredClip;
layout(location = 5) out vec4 prevUnjitteredClip;
layout(location = 6) out float prevViewDepth;
layout(location = 7) flat out uint motionValid;
#endif

layout(set = 0, binding = 2, std430) readonly buffer Instances {
    InstanceGpu values[];
} instanceBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];
#ifdef GBUFFER_MOTION
layout(set = 0, binding = 2, std430) readonly buffer TemporalViews {
    TemporalViewGpu value;
} temporalViewBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer PrevTransforms {
    InstancePrevTransformGpu values[];
} prevTransformBuffers[];
#endif

void main() {
    InstanceGpu item =
        instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    vec4 curWorldPos = item.modelMatrix * vec4(position, 1.0);
    gl_Position = frame.viewProj * curWorldPos;
    outUv = uv;
    mat3 worldNormal =
        mat3(item.normalColumn0.xyz, item.normalColumn1.xyz, item.normalColumn2.xyz);
    viewNormal = mat3(frame.view) * worldNormal * normal;
    float sign = determinant(mat3(item.modelMatrix)) < 0.0 ? -1.0 : 1.0;
    viewTangentAndSign =
        vec4(mat3(frame.view) * mat3(item.modelMatrix) * tangent.xyz, tangent.w * sign);
    materialIndex = item.materialIndex;
#ifdef GBUFFER_MOTION
    TemporalViewGpu tv =
        temporalViewBuffers[nonuniformEXT(pc.params.temporalViewSlot)].value;
    curUnjitteredClip = tv.currentUnjitteredViewProj * curWorldPos;
    bool hasPrev =
        (tv.temporalFlags.x != 0u) && (uint(gl_InstanceIndex) < tv.temporalFlags.y);
    if (hasPrev) {
        InstancePrevTransformGpu prevItem =
            prevTransformBuffers[nonuniformEXT(pc.params.prevTransformsSlot)]
                .values[gl_InstanceIndex];
        if (prevItem.meta.x != 0u) {
            vec4 prevWorldPos = prevItem.prevModelMatrix * vec4(position, 1.0);
            prevUnjitteredClip = tv.previousUnjitteredViewProj * prevWorldPos;
            prevViewDepth = -(tv.previousView * prevWorldPos).z;
            motionValid = 1u;
        } else {
            prevUnjitteredClip = curUnjitteredClip;
            prevViewDepth = 0.0;
            motionValid = 0u;
        }
    } else {
        prevUnjitteredClip = curUnjitteredClip;
        prevViewDepth = 0.0;
        motionValid = 0u;
    }
#endif
}
#endif // GBUFFER_VERTEX

#ifdef GBUFFER_FRAGMENT
#include "common/material_alpha.glsl"
#include "shared/MaterialGpu.h"
#include "shared/params/GeometryParams.h"

#ifdef GBUFFER_MOTION
layout(push_constant) uniform Push {
    RenderGeometryMotionPushParams params;
} pc;
#else
layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
} pc;
#endif

layout(location = 0) in vec2 uv;
layout(location = 1) in vec3 viewNormal;
layout(location = 2) flat in uint materialIndex;
layout(location = 3) in vec4 viewTangentAndSign;
#ifdef GBUFFER_MOTION
layout(location = 4) in vec4 curUnjitteredClip;
layout(location = 5) in vec4 prevUnjitteredClip;
layout(location = 6) in float prevViewDepth;
layout(location = 7) flat in uint motionValid;
#endif

layout(location = 0) out vec4 gBaseColor;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec2 gMaterial;
layout(location = 3) out vec4 gEmissiveAo;
#ifdef GBUFFER_MOTION
layout(location = 4) out vec4 gMotion;

bool arFiniteFloat(float v) {
    return !isnan(v) && !isinf(v);
}

bool arFiniteVec2(vec2 v) {
    return arFiniteFloat(v.x) && arFiniteFloat(v.y);
}
#endif

layout(set = 0, binding = 2, std430) readonly buffer Materials {
    MaterialGpu values[];
} materialBuffers[];

void main() {
    MaterialGpu material =
        materialBuffers[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    vec2 sampleUv = arMaterialSampleUv(material, uv);
    // BaseColor and Emissive views use hardware VK_FORMAT_R8G8B8A8_SRGB so texture() returns linear RGB.
    vec4 linear = arSampleMaterialBaseColor(material, sampleUv, pc.params.samplerSlot);
    if (arShouldDiscardAlphaMask(material, linear.a)) {
        discard;
    }

    vec3 shadingNormal = normalize(viewNormal);
    vec3 emissive = vec3(0.0);
    float ao = 1.0;
    uint flags = material.flagsAndMeta.x;
    vec4 mrTex = arSampleMaterialTexture(material.textureSlots0.y, pc.params.samplerSlot, sampleUv);
    vec2 dataFactor = material.metallicRoughnessAoCutoff.xy;

    if ((flags & 8u) != 0u && !gl_FrontFacing) {
        shadingNormal = -shadingNormal;
    }
    if ((flags & 1u) != 0u) {
        vec3 tangent =
            viewTangentAndSign.xyz - shadingNormal * dot(shadingNormal, viewTangentAndSign.xyz);
        float tangentLenSq = dot(tangent, tangent);
        if (tangentLenSq > 1e-8) {
            tangent *= inversesqrt(tangentLenSq);
            vec3 bitangent = cross(shadingNormal, tangent) * viewTangentAndSign.w;
            vec3 mapNormal =
                arSampleMaterialTexture(material.textureSlots0.z, pc.params.samplerSlot, sampleUv)
                        .xyz *
                    2.0 -
                1.0;
            mapNormal.xy *= material.emissiveFactorAndNormalScale.w;
            float mapLenSq = dot(mapNormal, mapNormal);
            if (mapLenSq > 1e-8) {
                mapNormal *= inversesqrt(mapLenSq);
                shadingNormal = normalize(
                    tangent * mapNormal.x + bitangent * mapNormal.y + shadingNormal * mapNormal.z);
            }
        }
    }

    emissive = material.emissiveFactorAndNormalScale.xyz;
    if ((flags & 2u) != 0u) {
        emissive *=
            arSampleMaterialTexture(material.textureSlots0.w, pc.params.samplerSlot, sampleUv).rgb;
    }
    if ((flags & 4u) != 0u) {
        float occ =
            arSampleMaterialTexture(material.textureSlots1.x, pc.params.samplerSlot, sampleUv).r;
        ao = mix(1.0, occ, clamp(material.metallicRoughnessAoCutoff.z, 0.0, 1.0));
    }
    vec2 materialOut = mrTex.bg * dataFactor;
    gBaseColor = linear;
    gNormal = vec4(shadingNormal, 0.0);
    gMaterial = materialOut;
    gEmissiveAo = vec4(min(max(emissive, vec3(0.0)), vec3(65504.0)), ao);
#ifdef GBUFFER_MOTION
    vec4 motionOut = vec4(0.0);
    if (motionValid != 0u && arFiniteFloat(curUnjitteredClip.w) &&
        arFiniteFloat(prevUnjitteredClip.w) && curUnjitteredClip.w > 1e-6 &&
        prevUnjitteredClip.w > 1e-6 && arFiniteFloat(prevViewDepth) && prevViewDepth > 0.0 &&
        prevViewDepth <= 65504.0) {
        vec2 curNdc = curUnjitteredClip.xy / curUnjitteredClip.w;
        vec2 prevNdc = prevUnjitteredClip.xy / prevUnjitteredClip.w;
        float prevNdcZ = prevUnjitteredClip.z / prevUnjitteredClip.w;
        // Top-left UV origin (+X right, +Y down) matching negative-height viewport:
        //   uv(clip) = (0.5 + 0.5*x/w, 0.5 - 0.5*y/w)
        //   motionUV = prevUV - curUV
        vec2 curUv = vec2(0.5 + 0.5 * curNdc.x, 0.5 - 0.5 * curNdc.y);
        vec2 prevUv = vec2(0.5 + 0.5 * prevNdc.x, 0.5 - 0.5 * prevNdc.y);
        vec2 motionUv = prevUv - curUv;
        if (arFiniteVec2(motionUv) && abs(motionUv.x) <= 65000.0 && abs(motionUv.y) <= 65000.0) {
            // Distinguish Motion Valid (0.5: velocity mathematically defined, but previous sample
            // fell outside [0,1]^2 screen UV or Reverse-Z [0,1] depth range) from History Valid
            // (1.0: both velocity AND prior screen/frustum projection are in bounds for TA-04).
            bool prevInScreen = prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 &&
                                prevUv.y <= 1.0;
            bool prevInClipDepth = arFiniteFloat(prevNdcZ) && prevNdcZ >= 0.0 && prevNdcZ <= 1.0;
            float validCode = (prevInScreen && prevInClipDepth) ? 1.0 : 0.5;
            motionOut = vec4(motionUv, prevViewDepth, validCode);
        }
    }
    gMotion = motionOut;
#endif
}
#endif // GBUFFER_FRAGMENT
