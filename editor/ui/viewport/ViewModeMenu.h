#pragma once

#include "editor/ui/panels/IEditorPanel.h"
#include "editor/ui/viewport/ViewModeController.h"

#include <array>

namespace ar::app {

// Draws the unified grouped view-mode selector shared by the top Render menu and the Scene View
// toolbar popup. When filterBuf != nullptr, renders a compact search box that filters across all
// groups by label, stableId, or group name. Returns true if the user selected a view mode.
bool drawViewModeMenuItems(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::array<char, 64>* filterBuf = nullptr);

} // namespace ar::app
