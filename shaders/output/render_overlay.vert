#version 450
#include "shared/params/OutputParams.h"

layout(location = 0) in vec2 inPosition;
layout(location = 1) in vec2 inUv;
layout(location = 2) in vec4 inColor;

layout(push_constant) uniform RenderOverlayPush {
    RenderOverlayPushParams params;
} pc;

layout(location = 0) out vec2 outUv;
layout(location = 1) out vec4 outColor;

void main() {
    outUv = inUv;
    outColor = inColor;
    vec2 scale = vec2(pc.params.scaleX, pc.params.scaleY);
    vec2 translate = vec2(pc.params.translateX, pc.params.translateY);
    gl_Position = vec4(inPosition * scale + translate, 0.0, 1.0);
}
