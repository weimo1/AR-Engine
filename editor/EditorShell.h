#pragma once

#include "editor/core/EditorFrameTypes.h"
#include "editor/ThumbnailManager.h"
#include "editor/core/CommandService.h"

namespace ar::app {

// Application-owned single-window dockable editor workbench. Dear ImGui types stay private inside
// EditorShell.cpp; draw commands are exported as RHI OverlayDrawList referencing logical texture
// IDs (font + offscreen Scene View).
class EditorShell {
public:
    explicit EditorShell(EditorShellConfig config = {});
    ~EditorShell();

    EditorShell(const EditorShell&) = delete;
    EditorShell& operator=(const EditorShell&) = delete;

    [[nodiscard]] EditorFontBuildResult buildFontAtlas();
    [[nodiscard]] EditorFrameActions tick(const EditorFrameInput& input);

    void setPureViewportMode(bool pure);
    [[nodiscard]] bool pureViewportMode() const noexcept;

    void setSelection(EditorSelection selection) noexcept;
    [[nodiscard]] EditorSelection selection() const noexcept;

    void setPanelVisibility(EditorPanelVisibility visibility) noexcept;
    [[nodiscard]] EditorPanelVisibility panelVisibility() const noexcept;

    void requestResetLayout() noexcept;
    void setStatus(bool ok, std::string message);
    void saveStateNow();
    // Shared document guard for OS close and menu close; next tick decides/presents the modal.
    void requestExit();
    [[nodiscard]] std::uint64_t hierarchyTreeBuildCount() const noexcept;

    [[nodiscard]] CommandService& commands() noexcept;
    [[nodiscard]] const CommandService& commands() const noexcept;
    FrameEditReceipt flushCommands(ICommandBackend& backend, CommandFlushOptions options = {});

    void notifySceneSaved(bool succeeded, std::string message = {});
    void markSceneDirty() noexcept;
    [[nodiscard]] bool isSceneDirty() const noexcept;
    void setGizmoMode(GizmoMode mode) noexcept;
    [[nodiscard]] GizmoMode gizmoMode() const noexcept;
    void openRenderSettingsPage(std::string_view pageKey) noexcept;
    [[nodiscard]] std::string_view activeRenderSettingsPageKey() const noexcept;
    std::size_t pumpThumbnails(
        const ThumbnailManager::RegisterFn& registerFn,
        const ThumbnailManager::UnregisterFn& unregisterFn);
    void shutdownThumbnails(const ThumbnailManager::UnregisterFn& unregisterFn);
    void refreshContentBrowser(const std::filesystem::path& selectRelativePath = {});

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::app
