#pragma once

#include "render/graph/RenderGraphTypes.h"
#include "render/frame/RenderPipelineTypes.h"
#include "render/graph/SharedSamplerSlots.h"

namespace ar::render {

// Grouped per-view frame resource blackboard (inspired by Flower GBufferTextures/RenderHistoryInfo
// and UE5 SceneTextures). Separates current-frame G-Buffer, shadow maps, previous-frame history,
// and lighting/post-processing outputs so depth/color versions stay unambiguous across stages.
struct FrameBlackboard {
    GBufferOutputs gbuffer{};

    struct Shadow {
        RgTexture directionalDepth{}; // Directional light shadow depth map (2D or 4-layer 2DArray).
        RgBuffer cascadeBuffer{};     // Optional ShadowCascadeGpu SSBO when isCsm is true.
        RgBuffer sdsmDepthRange{};    // Optional T145 SceneDepthRangeGpu SSBO.
        RgBuffer sdsmStats{};         // Optional T145 SdsmReadbackStatsGpu SSBO.
        RgTexture sdsmDebugVis{};     // Optional T145 SDSM diagnostic RGBA16F texture.
        bool isCsm = false;
        bool isAdaptiveRange = false;
        std::uint32_t cascadeCount = 1u;
        bool visualizeCascades = false;
    } shadow;

    struct Visibility {
        RgTexture hzbFurthest{};
        RgTexture hzbClosest{};
        RgTexture hzbDebugVis{};
        RgBuffer occlusionDiag{};
        RgBuffer occlusionSummary{};
        RgBuffer occlusionStats{};
    } visibility;

    struct History {
        RgTexture prevSceneDepth{};  // Previous-frame main camera depth.
        RgTexture prevHzbFurthest{}; // Previous-frame furthest HZB pyramid.
        RgTexture prevHzbClosest{};  // Previous-frame closest HZB pyramid.
        RgTexture prevHdrColor{};    // Previous-frame HDR scene color (TAA/SSR).
        RgTexture prevAo{};          // Previous-frame Temporal GTAO history (R8Unorm).
    } history;

    struct Post {
        RgTexture screenSpaceAo{}; // Screen-space AO (GTAO/SSAO) output.
        RgTexture
            gtaoDebugVis{}; // Optional GTAO temporal diagnostic output (zero history pollution).
        RgTexture hdrSceneColor{};   // Current linear HDR scene color (lighting -> skybox -> taa ->
                                     // sharpen -> lab).
        RgTexture taaDebugVis{};     // Optional TAA diagnostic output (zero pollution of history).
        RgTexture sharpenDebugVis{}; // Optional Sharpen diagnostic output (delta / local contrast).
        RgTexture bloom{};           // Multi-mip bloom contribution.
        RgTexture ldrTonemapped{};   // Tone-mapped LDR output.
    } post;

    struct Transparent {
        RgTexture oitAccum{};     // Transient RGBA16F Weighted Blended OIT accumulation.
        RgTexture oitRevealage{}; // Transient R16F Weighted Blended OIT revealage.
        RgTexture reactiveMask{}; // Optional R8Unorm Sorted transparency coverage mask for TAA.
    } transparent;

    RgBuffer cameraFrameBuffer{};
    RgBuffer directionalLightBuffer{};
    RgBuffer localLightsBuffer{};
    std::uint32_t localLightCount = 0u;
    SharedSamplerSlots samplers{};
};

} // namespace ar::render
