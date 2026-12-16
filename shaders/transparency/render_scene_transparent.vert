#version 450
#extension GL_EXT_nonuniform_qualifier : require
#include "shared/FrameGpu.h"
#include "shared/InstanceGpu.h"
#include "shared/params/TransparencyParams.h"

layout(location = 0) in vec3 position;
layout(location = 1) in vec2 uv;
layout(location = 2) in vec3 normal;
layout(location = 3) in vec4 tangent;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec3 outWorldPos;
layout(location = 2) out vec3 outWorldNormal;
layout(location = 3) out vec4 outWorldTangentAndSign;
layout(location = 4) flat out uint outMaterialIndex;
layout(location = 5) flat out float outDetSign;

layout(set = 0, binding = 2, std430) readonly buffer Instances {
    InstanceGpu values[];
}
instanceBuffers[];
layout(set = 0, binding = 2, std430) readonly buffer Frames {
    FrameGpu value;
}
frameBuffers[];
layout(push_constant) uniform Push {
    RenderTransparentPushParams params;
}
pc;

void main() {
    InstanceGpu item =
        instanceBuffers[nonuniformEXT(pc.params.instancesSlot)].values[gl_InstanceIndex];
    FrameGpu frame = frameBuffers[nonuniformEXT(pc.params.frameSlot)].value;
    vec4 worldPos4 = item.modelMatrix * vec4(position, 1.0);
    gl_Position = frame.viewProj * worldPos4;
    outUv = uv;
    outWorldPos = worldPos4.xyz;
    mat3 worldNormalMat =
        mat3(item.normalColumn0.xyz, item.normalColumn1.xyz, item.normalColumn2.xyz);
    outWorldNormal = worldNormalMat * normal;
    float detSign = determinant(mat3(item.modelMatrix)) < 0.0 ? -1.0 : 1.0;
    outWorldTangentAndSign = vec4(mat3(item.modelMatrix) * tangent.xyz, tangent.w * detSign);
    outMaterialIndex = item.materialIndex;
    outDetSign = detSign;
}
