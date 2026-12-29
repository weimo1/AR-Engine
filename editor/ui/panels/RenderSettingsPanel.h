#pragma once

#include "editor/ui/panels/IEditorPanel.h"
#include "editor/ui/settings/SettingsCommon.h"

namespace ar::app {

class RenderSettingsPanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "render_settings";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Render Settings";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::RightSecondary;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;

private:
    LightingPageState m_lightingState{};
    EffectPageId m_lastDrawnPage = EffectPageId::Overview;
};

} // namespace ar::app
