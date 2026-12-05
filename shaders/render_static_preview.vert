#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/InstanceGpu.h"
#include "shared/FrameGpu.h"
#include "shared/PushConstants.h"
layout(location=0) in vec3 position;
layout(location=1) in vec2 uv;
layout(location=0) out vec2 outUv;
layout(location=1) flat out uint materialIndex;
layout(set=0,binding=2,std430) readonly buffer Instances { InstanceGpu values[]; } instances[];
layout(set=0,binding=2,std430) readonly buffer Frames { FrameGpu value; } frames[];
layout(push_constant) uniform Push { RenderGeometryPushParams params; } pc;
void main() {
    InstanceGpu item=instances[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    gl_Position=frames[nonuniformEXT(pc.params.frameSlot)].value.viewProj * item.modelMatrix * vec4(position,1);
    outUv=uv;materialIndex=item.materialIndex;
}
