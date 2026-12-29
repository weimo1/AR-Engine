#version 450
// ShadowPass.cpp / Shadow -> ShadowDepth (D32Sfloat, standard-Z clear 1.0, positive-Y viewport)
// Variants (shaders.json variant_groups "shadow"):
//   - SHADOW_VERTEX                      : opaque depth-only (InstanceGpu[] + lightViewProj, no FS)
//   - SHADOW_VERTEX + SHADOW_ALPHA_MASK  : alpha-masked vertex (InstanceGpu[] + UV/materialIndex)
//   - SHADOW_FRAGMENT + SHADOW_ALPHA_MASK: alpha-masked discard (MaterialGpu[] + samplerSlot)

#if (defined(SHADOW_VERTEX) + defined(SHADOW_FRAGMENT)) != 1
#error Select exactly one stage: SHADOW_VERTEX or SHADOW_FRAGMENT
#endif

#ifdef SHADOW_VERTEX
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/InstanceGpu.h"
#include "shared/ShadowCascadeGpu.h"
#include "shared/params/LightingParams.h"

layout(push_constant) uniform Push {
    RenderShadowPushParams params;
} pc;

layout(location = 0) in vec3 position;
#ifdef SHADOW_ALPHA_MASK
layout(location = 1) in vec2 uv;
layout(location = 0) out vec2 outUv;
layout(location = 1) flat out uint materialIndex;
#endif

layout(set = 0, binding = 2, std430) readonly buffer Instances {
    InstanceGpu values[];
} instanceBuffers[];

layout(set = 0, binding = 2, std430) readonly buffer ShadowCascades {
    ShadowCascadeGpu value;
} shadowCascadeBuffers[];

void main() {
    InstanceGpu instance =
        instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    mat4 lightVP = pc.params.lightViewProj;
    if ((pc.params.flags & kShadowPushUseGpuCascade) != 0u) {
        uint ci = min(pc.params.cascadeIndex, kMaxShadowCascadesGpu - 1u);
        lightVP = shadowCascadeBuffers[nonuniformEXT(pc.params.cascadeBufferSlot)]
                      .value.lightViewProj[ci];
    }
    gl_Position = lightVP * (instance.modelMatrix * vec4(position, 1.0));
#ifdef SHADOW_ALPHA_MASK
    outUv = uv;
    materialIndex = instance.materialIndex;
#endif
}
#endif // SHADOW_VERTEX

#ifdef SHADOW_FRAGMENT
#include "common/material_alpha.glsl"
#include "shared/MaterialGpu.h"
#include "shared/params/LightingParams.h"

layout(push_constant) uniform Push {
    RenderShadowPushParams params;
} pc;

layout(location = 0) in vec2 uv;
layout(location = 1) flat in uint materialIndex;

layout(set = 0, binding = 2, std430) readonly buffer Materials {
    MaterialGpu values[];
} materialBuffers[];

void main() {
    MaterialGpu material =
        materialBuffers[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    if (arEvaluateAlphaMaskDiscard(material, uv, pc.params.samplerSlot)) {
        discard;
    }
}
#endif // SHADOW_FRAGMENT
