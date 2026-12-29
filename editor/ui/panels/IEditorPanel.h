#pragma once

#include "editor/ContentBrowserPanel.h"
#include "editor/EditorPreferences.h"
#include "editor/core/EditorFrameTypes.h"
#include "editor/EditorTypes.h"
#include "editor/SceneGizmo.h"
#include "editor/ThumbnailManager.h"
#include "editor/core/CommandService.h"
#include "editor/ui/viewport/ViewModeCatalog.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace ar::app {

inline constexpr std::size_t kEditorTimingHistoryLength = 120u;

enum class DockSlot : std::uint8_t {
    CenterViewport,
    RightTop,
    RightBottom,
    RightSecondary,
    BottomLeft,
    BottomRight,
    Floating,
};

struct RenderSettingsNavigation {
    EffectPageId activePage = EffectPageId::Overview;
    std::array<char, 64> searchBuf{};
    bool focusRenderSettingsRequested = false;
    bool focusSearchRequested = false;

    void openPage(EffectPageId page, EditorPanelVisibility& panels) noexcept {
        panels.renderSettings = true;
        activePage = page;
        searchBuf.fill('\0');
        focusSearchRequested = false;
        focusRenderSettingsRequested = true;
    }
};

// Narrow per-frame panel collaboration context (E-Arch-1). In E-Arch-3 this evolves into
// Layer-2 EditorContext holding pure CPU services.
struct EditorPanelContext {
    EditorPreferences& prefs;
    EditorSelection& selection;
    CommandService& commands;
    ConsoleBuffer& console;
    ContentBrowserPanel& contentBrowser;
    ThumbnailManager& thumbnails;
    std::filesystem::path& lastAssetRoot;
    bool& pendingThumbnailInvalidate;
    std::array<char, 128>& presetFilenameBuf;
    GizmoMode& gizmoMode;
    std::optional<GizmoDragState>& activeGizmoDrag;
    RenderSettingsNavigation& renderNav;
    bool& statusOk;
    std::string& statusMessage;
    const std::array<float, kEditorTimingHistoryLength>& cpuHistory;
    std::size_t cpuHistoryOffset = 0u;
    const std::array<float, kEditorTimingHistoryLength>& gpuHistory;
    std::size_t gpuHistoryOffset = 0u;
    double smoothedFrameSeconds = 0.0;
    float fbScaleX = 1.0F;
    float fbScaleY = 1.0F;
    bool currentlyRoaming = false;
    bool& sceneViewHovered;
};

class IEditorPanel {
public:
    virtual ~IEditorPanel() = default;

    [[nodiscard]] virtual std::string_view id() const noexcept = 0;
    [[nodiscard]] virtual std::string_view title() const noexcept = 0;
    [[nodiscard]] virtual DockSlot defaultDockSlot() const noexcept = 0;
    [[nodiscard]] virtual bool defaultVisible() const noexcept {
        return true;
    }

    virtual void
    onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) = 0;
};

} // namespace ar::app
