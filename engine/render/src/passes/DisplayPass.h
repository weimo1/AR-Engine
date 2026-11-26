#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// ACES tone-mapping + 8-channel debug display pass: reads Hdr (from SkyboxPass when enabled, or
// directly from DeferredLightingPass when skybox is disabled), GBuffer[4], Depth, and optional
// ShadowDepth, writing ViewportColor (editor offscreen) or Output (direct mode) with discard=true.
[[nodiscard]] PassDeclaration
declareDisplayPass(bool lightingActive, bool shadowsActive, bool editorViewport);

} // namespace ar::render::passes
