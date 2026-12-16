#version 450
#include "common/material_alpha.glsl"
#include "shared/params/LightingParams.h"
layout(location=0) in vec2 uv;
layout(location=1) flat in uint materialIndex;
layout(set=0,binding=2,std430) readonly buffer Materials { MaterialGpu values[]; } materialBuffers[];
layout(push_constant) uniform Push { RenderShadowPushParams params; } pc;
void main() {
    MaterialGpu material = materialBuffers[nonuniformEXT(pc.params.materialsSlot)].values[materialIndex];
    if (arEvaluateAlphaMaskDiscard(material, uv, pc.params.samplerSlot)) {
        discard;
    }
}
