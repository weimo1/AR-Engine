#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <array>
#include <optional>
#include <string>

#include "render/scene/StaticRenderInput.h"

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
    std::array<char, 256> m_hdrPathBuf{};
    bool m_hdrPathInitialized = false;
    bool m_hasDragInitialLight = false;
    std::optional<render::DirectionalLight> m_dragInitialLightOverride;
    std::string m_activeLightPreviewKey;
};

} // namespace ar::app
