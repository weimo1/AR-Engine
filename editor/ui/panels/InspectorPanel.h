#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <array>
#include <cstdint>
#include <string>

namespace ar::app {

class InspectorPanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "inspector";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Inspector";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::RightBottom;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;

private:
    std::array<char, 128> m_nodeRenameBuf{};
    std::uint64_t m_nodeRenameTargetId = 0u;
    std::string m_nodeRenameLastSynced;
    runtime::MaterialEditScope m_materialEditScope = runtime::MaterialEditScope::SharedMaterial;
    std::string m_activePreviewKey;
    scene::Transform m_previewInitialTransform{};
    scene::LocalLight m_previewInitialLight{};
    runtime::MaterialParameters m_previewInitialMaterial{};
    bool m_previewWasInstanceOverride = false;
};

} // namespace ar::app
