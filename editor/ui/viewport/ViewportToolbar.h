#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <array>

struct ImVec2;

namespace ar::app {

struct ViewportToolbarResult {
    bool hoveredOrActive = false;
};

// Draws the compact top Scene View toolbar (Camera, View Mode, Show, Effects, W/E/R, More)
// plus a conditional context bar when viewing a non-Lit debug output or when freezes are active.
// Drawn BEFORE computing the 3D scene image rect so picking, ImGuizmo, and drag-drop align to the
// exact remaining viewport area.
[[nodiscard]] ViewportToolbarResult drawViewportToolbar(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::array<char, 64>& viewFilterBuf,
    float availableWidth);

// Returns true if the given screen-space point lies inside the top-left Profiler HUD card
// (matching drawViewportProfilerOverlay's exact geometry). Used to gate Scene View drag-drop and
// scene hover without submitting ImGui items between ImGui::Image and BeginDragDropTarget.
[[nodiscard]] bool isPointInViewportProfilerOverlay(
    const EditorPanelContext& ctx,
    const EditorFrameInput& input,
    const ImVec2& imageMin,
    const ImVec2& imageSize,
    const ImVec2& point) noexcept;

// Draws the lightweight top-left Profiler HUD inside the 3D image rect. Returns true if an
// interactive button inside the overlay is hovered or clicked (preventing scene click-through).
[[nodiscard]] bool drawViewportProfilerOverlay(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    const ImVec2& imageMin,
    const ImVec2& imageSize);

} // namespace ar::app
