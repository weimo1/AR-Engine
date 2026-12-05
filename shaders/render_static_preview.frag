#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "common/bindless_access.glsl"
#include "shared/MaterialGpu.h"
#include "shared/PushConstants.h"
layout(location=0) in vec2 uv;
layout(location=1) flat in uint materialIndex;
layout(location=0) out vec4 color;
layout(set=0,binding=2,std430) readonly buffer Materials { MaterialGpu values[]; } materials[];
layout(push_constant) uniform Push { RenderGeometryPushParams params; } pc;
void main() {
    MaterialGpu material=materials[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    // The base-color view decodes sRGB exactly once; the output attachment performs encoding.
    // Compatibility preview deliberately ignores PBR factors and UV overrides.
    color=texture(sampler2D(gBindlessTex2D[nonuniformEXT(material.textureSlots0.x)],
        gBindlessSamplers[nonuniformEXT(pc.params.samplerSlot)]),uv);
}
