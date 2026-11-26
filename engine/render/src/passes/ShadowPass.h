#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// Directional shadow depth pass: clears and writes ShadowDepth (mip 0, layer 0, Depth aspect).
// When disabled, downstream Lighting/Display do not read ShadowDepth.
[[nodiscard]] PassDeclaration declareShadowPass(bool active);

} // namespace ar::render::passes
