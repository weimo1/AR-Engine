#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <array>

namespace ar::app {

class SceneViewPanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "scene_view";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Scene View";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::CenterViewport;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;

private:
    bool m_suppressUntilRelease = false;
    std::array<char, 64> m_viewFilterBuf{};
};

} // namespace ar::app
