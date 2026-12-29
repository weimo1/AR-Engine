#version 450
// DepthPrepassPass.cpp / T141 Main-View Reverse-Z Depth Prepass (Opaque + Alpha Mask)
// Variants (shaders.json variant_groups "depth_prepass"):
//   - DEPTH_PREPASS_VERTEX   : PackedStaticVertex (position + uv) + InstanceGpu[] + FrameGpu -> clip pos
//   - DEPTH_PREPASS_FRAGMENT : MaterialGpu[] + shared material sampler -> exact GBuffer alpha-mask discard
//
// Depth invariance guarantee:
//   - Vertex transform uses the exact same `frame.viewProj * (item.modelMatrix * vec4(position, 1.0))`
//     expression as shaders/geometry/gbuffer.glsl (and the same negative-height viewport & CullMode::None).
//   - Fragment cutout calls common/material_alpha.glsl::arEvaluateAlphaMaskDiscard, which skips
//     texture fetches for OPAQUE materials and matches GBuffer's UV/LOD/factor/cutoff for MASK materials.
//   - BLEND materials belong to the separate transparent bucket and never enter this pass.

#if (defined(DEPTH_PREPASS_VERTEX) + defined(DEPTH_PREPASS_FRAGMENT)) != 1
#error Select exactly one stage: DEPTH_PREPASS_VERTEX or DEPTH_PREPASS_FRAGMENT
#endif

#ifdef DEPTH_PREPASS_VERTEX
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/FrameGpu.h"
#include "shared/InstanceGpu.h"
#include "shared/params/GeometryParams.h"

layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
} pc;

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;

layout(location = 0) out vec2 outUv;
layout(location = 1) flat out uint materialIndex;

layout(set = 0, binding = 2, std430) readonly buffer Instances {
    InstanceGpu values[];
} instanceBuffers[];

layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
} frameBuffers[];

void main() {
    InstanceGpu item =
        instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    vec4 curWorldPos = item.modelMatrix * vec4(position, 1.0);
    gl_Position = frame.viewProj * curWorldPos;
    outUv = uv;
    materialIndex = item.materialIndex;
}
#endif // DEPTH_PREPASS_VERTEX

#ifdef DEPTH_PREPASS_FRAGMENT
#include "common/material_alpha.glsl"
#include "shared/MaterialGpu.h"
#include "shared/params/GeometryParams.h"

layout(push_constant) uniform Push {
    RenderGeometryPushParams params;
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
#endif // DEPTH_PREPASS_FRAGMENT
