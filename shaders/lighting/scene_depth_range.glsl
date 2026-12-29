#version 450
#extension GL_EXT_nonuniform_qualifier : require
// SceneDepthRangePass.cpp / T145.1 valid main-view depth range reduction (Reverse-Z, excludes sky 0.0).
// Variants (shaders.json variant_groups "sdsm_depth_range"):
//   - AR_SDSM_DEPTH_RANGE_INIT   = 1 -> render_scene_depth_range_init.comp   (1x1x1 sentinel init)
//   - AR_SDSM_DEPTH_RANGE_REDUCE = 1 -> render_scene_depth_range_reduce.comp (16x16 shared-mem reduction)

#include "common/bindless_access.glsl"
#include "shared/SdsmGpu.h"
#include "shared/params/LightingParams.h"

layout(push_constant) uniform Push {
    RenderSceneDepthRangePushParams params;
} pc;

layout(set = 0, binding = 2, std430) buffer DepthRangeBuffers {
    SceneDepthRangeGpu value;
} depthRangeBuffers[];

#if defined(AR_SDSM_DEPTH_RANGE_INIT) && (AR_SDSM_DEPTH_RANGE_INIT == 1)

layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

void main() {
    uint slot = nonuniformEXT(pc.params.rangeBufferSlot);
    depthRangeBuffers[slot].value.minDeviceZBits = kSdsmInvalidMinDeviceZBits;
    depthRangeBuffers[slot].value.maxDeviceZBits = kSdsmInvalidMaxDeviceZBits;
    depthRangeBuffers[slot].value.validPixelCount = 0u;
    depthRangeBuffers[slot].value.flags = 0u;
}

#elif defined(AR_SDSM_DEPTH_RANGE_REDUCE) && (AR_SDSM_DEPTH_RANGE_REDUCE == 1)

layout(local_size_x = 16, local_size_y = 16, local_size_z = 1) in;

shared uint sMinBits[256];
shared uint sMaxBits[256];
shared uint sValidCount[256];

void main() {
    uint localIdx = gl_LocalInvocationIndex;
    uint width = pc.params.width;
    uint height = pc.params.height;
    uint depthSlot = nonuniformEXT(pc.params.depthSlot);

    // Each thread samples a 2x2 pixel tile; out-of-bounds pixels are skipped (never clamped)
    // so odd/arbitrary extents produce an exact validPixelCount matching the CPU reference.
    uvec2 baseCoord = gl_GlobalInvocationID.xy * 2u;
    uint localMin = kSdsmInvalidMinDeviceZBits;
    uint localMax = kSdsmInvalidMaxDeviceZBits;
    uint localCount = 0u;

    for (uint dy = 0u; dy < 2u; ++dy) {
        uint py = baseCoord.y + dy;
        if (py >= height) {
            continue;
        }
        for (uint dx = 0u; dx < 2u; ++dx) {
            uint px = baseCoord.x + dx;
            if (px >= width) {
                continue;
            }
            float d = texelFetch(gBindlessTex2D[depthSlot], ivec2(px, py), 0).r;
            // Strictly exclude background (0.0), negative, >1.0, NaN, and Inf.
            if (!isnan(d) && !isinf(d) && d > 0.0 && d <= 1.0) {
                uint bits = floatBitsToUint(d);
                localMin = min(localMin, bits);
                localMax = max(localMax, bits);
                localCount += 1u;
            }
        }
    }

    sMinBits[localIdx] = localMin;
    sMaxBits[localIdx] = localMax;
    sValidCount[localIdx] = localCount;
    barrier();

    for (uint stride = 128u; stride > 0u; stride >>= 1u) {
        if (localIdx < stride) {
            sMinBits[localIdx] = min(sMinBits[localIdx], sMinBits[localIdx + stride]);
            sMaxBits[localIdx] = max(sMaxBits[localIdx], sMaxBits[localIdx + stride]);
            sValidCount[localIdx] += sValidCount[localIdx + stride];
        }
        barrier();
    }

    if (localIdx == 0u && sValidCount[0] > 0u) {
        uint rangeSlot = nonuniformEXT(pc.params.rangeBufferSlot);
        atomicMin(depthRangeBuffers[rangeSlot].value.minDeviceZBits, sMinBits[0]);
        atomicMax(depthRangeBuffers[rangeSlot].value.maxDeviceZBits, sMaxBits[0]);
        atomicAdd(depthRangeBuffers[rangeSlot].value.validPixelCount, sValidCount[0]);
    }
}

#else
#error Select exactly one variant: AR_SDSM_DEPTH_RANGE_INIT=1 or AR_SDSM_DEPTH_RANGE_REDUCE=1
#endif
