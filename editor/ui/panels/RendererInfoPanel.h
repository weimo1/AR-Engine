#pragma once

#include "editor/ui/panels/IEditorPanel.h"

namespace ar::app {

class RendererInfoPanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "renderer_info";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Renderer Info";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::RightSecondary;
    }
    [[nodiscard]] bool defaultVisible() const noexcept override {
        return false;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;
};

} // namespace ar::app
