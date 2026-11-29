#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/InstanceGpu.h"
#include "shared/FrameGpu.h"
#include "shared/PushConstants.h"

// Position/normal fetch four components from the existing 48B vertex layout. The overlapping
// fourth component is intentionally ignored, matching RHI's available 32-bit vertex formats.
layout(location=0) in vec4 position;
layout(location=1) in vec2 uv;
layout(location=2) in vec4 normal;
layout(location=3) in vec4 tangent;
layout(location=0) out vec2 outUv;
layout(location=1) out vec3 viewNormal;
layout(location=2) flat out uint materialIndex;
layout(location=3) out vec4 viewTangentAndSign;
layout(set=0,binding=2,std430) readonly buffer Instances { InstanceGpu values[]; } instanceBuffers[];
layout(set=0,binding=2,std430) readonly buffer Frames { FrameGpu value; } frameBuffers[];
layout(push_constant) uniform Push { RenderGeometryPushParams params; } pc;
void main() {
    InstanceGpu item=instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    FrameGpu frame=frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    gl_Position=frame.viewProj*item.modelMatrix*vec4(position.xyz,1.0);
    outUv=uv;
    mat3 worldNormal=mat3(item.normalColumn0.xyz,item.normalColumn1.xyz,item.normalColumn2.xyz);
    viewNormal=mat3(frame.view)*worldNormal*normal.xyz;
    float sign=determinant(mat3(item.modelMatrix))<0.0 ? -1.0 : 1.0;
    viewTangentAndSign=vec4(mat3(frame.view)*mat3(item.modelMatrix)*tangent.xyz,tangent.w*sign);
    materialIndex=item.materialIndex;
}
