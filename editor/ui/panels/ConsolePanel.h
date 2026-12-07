#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <array>

namespace ar::app {

class ConsolePanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "console";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Console";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::BottomRight;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;

private:
    ConsoleFilter m_filter{};
    std::array<char, 128> m_searchBuf{};
};

} // namespace ar::app
