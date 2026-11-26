#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// Reverse-Z skybox pass: reads Depth (FragmentSample) and indirect EnvSkybox (1 mip x 6 faces),
// preserves lit foreground Hdr (ColorWrite, discard=false), and writes sky radiance where
// depth == 0.0. When disabled, DisplayPass directly consumes DeferredLightingPass's Hdr output.
[[nodiscard]] PassDeclaration declareSkyboxPass(
    bool skyboxActive,
    const PresentationGraphImages& images,
    std::vector<GraphSubresourceState>& imports);

} // namespace ar::render::passes
