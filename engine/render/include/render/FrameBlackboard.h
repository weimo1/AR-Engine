#pragma once

#include "render/RenderGraphTypes.h"
#include "render/SharedSamplerSlots.h"

namespace ar::render {

// Canonical G-Buffer texture bundle shared directly by GBufferPass (producer),
// DeferredLightingPass, SkyboxPass, and DisplayPass (consumers) with zero field copying.
struct GBufferOutputs {
    RgTexture baseColor{};
    RgTexture normal{};
    RgTexture material{};
    RgTexture emissiveAo{};
    RgTexture depth{};
};

// Grouped per-view frame resource blackboard (inspired by Flower GBufferTextures/RenderHistoryInfo
// and UE5 SceneTextures). Separates current-frame G-Buffer, shadow maps, previous-frame history,
// and lighting/post-processing outputs so depth/color versions stay unambiguous across stages.
struct FrameBlackboard {
    GBufferOutputs gbuffer{};

    struct Shadow {
        RgTexture directionalDepth{}; // Directional light shadow depth map.
    } shadow;

    struct History {
        RgTexture prevSceneDepth{};  // Previous-frame main camera depth.
        RgTexture prevHzbFurthest{}; // Previous-frame furthest HZB pyramid.
        RgTexture prevHzbClosest{};  // Previous-frame closest HZB pyramid.
        RgTexture prevHdrColor{};    // Previous-frame HDR scene color (TAA/SSR).
    } history;

    struct Post {
        RgTexture screenSpaceAo{}; // Screen-space AO (GTAO/SSAO) output.
        RgTexture hdrSceneColor{}; // Current linear HDR scene color (lighting -> skybox -> lab).
        RgTexture bloom{};         // Multi-mip bloom contribution.
        RgTexture ldrTonemapped{}; // Tone-mapped LDR output.
    } post;

    struct Transparent {
        RgTexture oitAccum{};     // Transient RGBA16F Weighted Blended OIT accumulation.
        RgTexture oitRevealage{}; // Transient R16F Weighted Blended OIT revealage.
    } transparent;

    RgBuffer frameCameraUbo{};
    RgBuffer lightUbo{};
    RgBuffer localLightsBuffer{};
    std::uint32_t localLightCount = 0u;
    SharedSamplerSlots samplers{};
};

} // namespace ar::render
