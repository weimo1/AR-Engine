#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// Deferred PBR + IBL + directional shadow lighting pass: samples GBuffer[4], Depth, optional
// ShadowDepth, and indirect environment maps (Diffuse/Specular/BRDF), overwriting linear Hdr.
[[nodiscard]] PassDeclaration declareDeferredLightingPass(
    bool lightingActive,
    bool shadowsActive,
    bool environmentReady,
    const PresentationGraphImages& images,
    std::vector<GraphSubresourceState>& imports);

} // namespace ar::render::passes
