#version 450
#include "common/transparent_surface.glsl"

layout(location = 0) in vec2 inUv;
layout(location = 1) in vec3 inWorldPos;
layout(location = 2) in vec3 inWorldNormal;
layout(location = 3) in vec4 inWorldTangentAndSign;
layout(location = 4) flat in uint inMaterialIndex;
layout(location = 5) flat in float inDetSign;

layout(push_constant) uniform Push {
    RenderTransparentPushParams params;
}
pc;

layout(location = 0) out vec4 outHdrColor;

void main() {
    ArTransparentSurface s = arEvaluateTransparentSurface(
        pc.params,
        inUv,
        inWorldPos,
        inWorldNormal,
        inWorldTangentAndSign,
        inMaterialIndex,
        inDetSign);
    outHdrColor = vec4(s.radiance * s.alpha, s.alpha);
}
