#pragma once

#include "editor/ui/panels/IEditorPanel.h"

namespace ar::app {

class ContentBrowserPanelAdapter final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "content_browser";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Content Browser";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::BottomLeft;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;
};

} // namespace ar::app
