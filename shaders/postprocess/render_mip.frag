#version 450
// MipChainPass.cpp / MipChain.<mip> -> PostprocessMipChain (RGBA16F box reduction)
// Textures: sourceSlot (full-res HDR for mip 0, previous mip for mip > 0)
#include "common/bindless_access.glsl"
#include "shared/params/OutputParams.h"
layout(push_constant) uniform Push {
    RenderMipPushParams params;
}
pc;
layout(location = 0) out vec4 color;
void main() {
    uvec2 sourceSize = uvec2(arTexSize2D(pc.params.sourceSlot, 0));
    uvec2 destinationSize = uvec2(pc.params.destinationWidth, pc.params.destinationHeight);
    uvec2 pixel = uvec2(gl_FragCoord.xy);
    uvec2 begin = (pixel * sourceSize) / destinationSize;
    uvec2 end = ((pixel + uvec2(1)) * sourceSize) / destinationSize;
    color = vec4(0);
    for (uint y = begin.y; y < end.y; ++y) {
        for (uint x = begin.x; x < end.x; ++x) {
            color += arFetch2D(pc.params.sourceSlot, ivec2(x, y), 0);
        }
    }
    color /= float((end.x - begin.x) * (end.y - begin.y));
}
