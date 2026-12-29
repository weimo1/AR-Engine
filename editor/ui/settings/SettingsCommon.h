#pragma once

#include "editor/ui/panels/IEditorPanel.h"
#include "editor/ui/viewport/ViewModeCatalog.h"
#include "editor/ui/viewport/ViewModeController.h"
#include "render/scene/StaticRenderInput.h"

#include <array>
#include <initializer_list>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace ar::app {

// Persistent UI state for the Sun & Sky page (lives inside RenderSettingsPanel so switching pages
// never loses the user's HDR path text or active directional light preview bookkeeping).
struct LightingPageState {
    std::array<char, 256> hdrPathBuf{};
    bool hdrPathInitialized = false;
    bool hasDragInitialLight = false;
    std::optional<render::DirectionalLight> dragInitialLightOverride;
    std::string activeLightPreviewKey;

    void finalizeActiveLightDrag(EditorPanelContext& ctx) noexcept;
};

struct SettingsSearchEntry {
    EffectPageId page = EffectPageId::Overview;
    const char* title = "";
    const char* pathLabel = "";
    const char* keywords = "";
};

[[nodiscard]] std::span<const SettingsSearchEntry> settingsSearchCatalog() noexcept;
[[nodiscard]] bool settingsQueryMatches(std::string_view text, std::string_view query) noexcept;

// Shared compact config-source badge & context menu (replaces permanent Inherit/Factory buttons
// after every slider while preserving all 3-tier INI semantics).
void drawConfigKeyContext(
    std::string_view key, const EditorFrameInput& input, EditorFrameActions& actions);

// Shared Visualization quick-switch strip inside effect detail pages. Each strip pushes its own
// ImGui ID scope so multiple strips on the same page (e.g. Anti-Aliasing) never collide.
void drawVisualizationStrip(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::initializer_list<ViewModeId> modes,
    const char* stripId = "primary");

// Formats an optional GPU duration honestly without spoofing 0 ms when waiting/disabled.
[[nodiscard]] std::string formatOptionalGpuMs(
    const std::optional<double>& value, bool gpuAvailable, const char* inactiveLabel = "waiting");

// Draws a compact pipeline stage row: "Stage Name ...... 0.123 ms" (or disabled/waiting status).
void drawPipelineStageRow(
    const char* stageName,
    bool active,
    const std::optional<double>& gpuMs,
    bool gpuAvailable,
    const char* disabledReason = "off");

// Domain detail pages (each pushes its own unique ImGui ID scope to prevent cross-page collisions
// such as Shadows "Depth Bias" vs Visibility "Depth Bias").
void drawLightingSettingsPage(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    LightingPageState& state);

void drawShadowSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawGtaoSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawVisibilitySettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawTransparencySettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawAntiAliasingSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawBloomSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawColorExposureSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawSharpenSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

void drawShaderLabSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

} // namespace ar::app
