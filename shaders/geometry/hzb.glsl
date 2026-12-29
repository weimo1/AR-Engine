#version 450
// HzbPass.cpp / T139 Full-Resolution R32Float HZB Depth Pyramid (8x8 compute per mip)
// Variants:
//   - render_hzb_copy.comp   (AR_HZB_FROM_DEPTH=1): Mip 0 copy from Reverse-Z D32Sfloat depth
//   - render_hzb_reduce.comp (AR_HZB_FROM_DEPTH=0): Mip i-1 -> Mip i conservative reduction
//
// Reverse-Z semantics (near = 1, far/background = 0):
//   - Furthest (default): min over all covered source texels, preserving 0.0 background;
//     any non-finite or negative depth is conservatively mapped to 0.0 so invalid values
//     can never synthesize a fake occluder wall.
//   - Closest (kHzbBuildFlagClosest): max over covered source texels (on-demand).
//
// Odd-dimension & 1xN safety:
//   Each destination texel i covers source half-open interval:
//     lo = floor(i * srcSize / dstSize)
//     hi = ceil((i + 1) * srcSize / dstSize)
//   Computed via quotient-remainder arithmetic to prevent 32-bit unsigned overflow.
#include "common/bindless_access.glsl"
#include "shared/params/GeometryParams.h"

#ifndef AR_HZB_FROM_DEPTH
#define AR_HZB_FROM_DEPTH 0
#endif

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 1, r32f) uniform writeonly image2D gBindlessStorageR32F[];

#if AR_HZB_FROM_DEPTH
layout(push_constant) uniform RenderHzbCopyPush {
    RenderHzbCopyPushParams params;
} pc;
#else
layout(push_constant) uniform RenderHzbReducePush {
    RenderHzbReducePushParams params;
} pc;
#endif

float sanitizeDeviceDepth(float z) {
    if (isnan(z) || isinf(z) || z < 0.0 || z > 1.0) {
        return 0.0;
    }
    return z;
}

#if !AR_HZB_FROM_DEPTH
// Overflow-safe exact floor(idx * srcSize / dstSize).
uint mapLo(uint idx, uint srcSize, uint dstSize) {
    uint q = srcSize / dstSize;
    uint r = srcSize - q * dstSize;
    return idx * q + (idx * r) / dstSize;
}

// Overflow-safe exact ceil((idx + 1) * srcSize / dstSize).
uint mapHi(uint idx, uint srcSize, uint dstSize) {
    uint nextIdx = idx + 1u;
    uint q = srcSize / dstSize;
    uint r = srcSize - q * dstSize;
    uint rem = nextIdx * r;
    uint ceilRem = (rem == 0u) ? 0u : ((rem - 1u) / dstSize + 1u);
    return min(nextIdx * q + ceilRem, srcSize);
}
#endif

void main() {
    uvec2 coord = gl_GlobalInvocationID.xy;
#if AR_HZB_FROM_DEPTH
    if (coord.x >= pc.params.width || coord.y >= pc.params.height) {
        return;
    }
    float z = sanitizeDeviceDepth(arFetch2D(pc.params.depthSlot, ivec2(coord), 0).r);
    imageStore(
        gBindlessStorageR32F[nonuniformEXT(pc.params.dstSlot)],
        ivec2(coord),
        vec4(z, 0.0, 0.0, 0.0));
#else
    if (coord.x >= pc.params.dstWidth || coord.y >= pc.params.dstHeight) {
        return;
    }
    uint loX = min(mapLo(coord.x, pc.params.srcWidth, pc.params.dstWidth), pc.params.srcWidth - 1u);
    uint hiX = max(loX + 1u, mapHi(coord.x, pc.params.srcWidth, pc.params.dstWidth));
    uint loY = min(mapLo(coord.y, pc.params.srcHeight, pc.params.dstHeight), pc.params.srcHeight - 1u);
    uint hiY = max(loY + 1u, mapHi(coord.y, pc.params.srcHeight, pc.params.dstHeight));

    bool buildClosest = (pc.params.modeFlags & kHzbBuildFlagClosest) != 0u;
    float acc = buildClosest ? 0.0 : 1.0;

    for (uint y = loY; y < hiY; ++y) {
        for (uint x = loX; x < hiX; ++x) {
            float s = sanitizeDeviceDepth(arFetch2D(pc.params.srcSlot, ivec2(x, y), 0).r);
            acc = buildClosest ? max(acc, s) : min(acc, s);
        }
    }

    imageStore(
        gBindlessStorageR32F[nonuniformEXT(pc.params.dstSlot)],
        ivec2(coord),
        vec4(acc, 0.0, 0.0, 0.0));
#endif
}
