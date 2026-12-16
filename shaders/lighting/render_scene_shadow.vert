#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/InstanceGpu.h"
#include "shared/params/LightingParams.h"
layout(location=0) in vec3 position;
layout(set=0,binding=2,std430) readonly buffer Instances { InstanceGpu values[]; } instanceBuffers[];
layout(push_constant) uniform Push { RenderShadowPushParams params; } pc;
void main() {
    InstanceGpu instance=instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    gl_Position=pc.params.lightViewProj*instance.modelMatrix*vec4(position,1.0);
}
