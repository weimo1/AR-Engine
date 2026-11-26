#pragma once

#include "passes/FramePassResources.h"

namespace ar::render::passes {

// UI / editor overlay pass: in EditorViewport mode samples ViewportColor (when active) and clears
// swapchain Output (discard=true); in Direct mode composites over DisplayPass Output
// (discard=false).
[[nodiscard]] PassDeclaration
declareOverlayPass(bool editorViewport, bool viewportActive, bool overlayActive);

} // namespace ar::render::passes
