#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <memory>
#include <vector>

namespace ar::app {

// Owns the registered panel collection and manages the main Dockspace host, top menu bar,
// default Flower-style large-viewport dock layout, and unsaved exit modal.
class EditorWorkbench {
public:
    EditorWorkbench() = default;

    template <typename TPanel> TPanel& registerPanel(std::unique_ptr<TPanel> panel) {
        TPanel& ref = *panel;
        m_panels.push_back(std::move(panel));
        return ref;
    }

    void drawDockHostAndMenuBar(
        EditorPanelContext& ctx,
        const EditorFrameInput& input,
        EditorFrameActions& actions,
        bool loadedIniFromDisk,
        bool& layoutInitialized,
        bool& resetLayoutRequested,
        bool& unsavedExitPopupRequested,
        bool& menuRequestedPureToggle);

    void
    drawPanels(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions);

    void drawUnsavedExitModal(bool& unsavedExitPopupRequested, EditorFrameActions& actions) const;

private:
    static void buildDefaultDockLayout(
        unsigned int dockspaceId,
        float width,
        float height,
        bool loadedIniFromDisk,
        EditorPreferences& prefs);

    std::vector<std::unique_ptr<IEditorPanel>> m_panels;
};

} // namespace ar::app
