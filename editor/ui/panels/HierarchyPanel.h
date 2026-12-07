#pragma once

#include "editor/ui/panels/IEditorPanel.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace ar::app {

class HierarchyPanel final : public IEditorPanel {
public:
    [[nodiscard]] std::string_view id() const noexcept override {
        return "hierarchy";
    }
    [[nodiscard]] std::string_view title() const noexcept override {
        return "Hierarchy";
    }
    [[nodiscard]] DockSlot defaultDockSlot() const noexcept override {
        return DockSlot::RightTop;
    }

    void onDraw(EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions)
        override;

    [[nodiscard]] std::uint64_t treeBuildCount() const noexcept {
        return m_cachedTree.buildCount;
    }

private:
    struct CachedHierarchyTree {
        std::uint64_t sceneGeneration = 0u;
        std::uint64_t revision = 0u;
        std::size_t nodeCount = 0u;
        std::vector<std::size_t> roots;
        std::vector<std::vector<std::size_t>> childrenByNodeIndex;
        std::vector<std::string> labels;
        std::uint64_t buildCount = 0u;
    };

    struct HierarchyStackFrame {
        std::size_t nodeIndex = 0u;
        bool popTree = false;
    };

    void ensureHierarchyTree(const runtime::SceneOutline& outline);

    CachedHierarchyTree m_cachedTree{};
    std::vector<HierarchyStackFrame> m_stackScratch;
};

} // namespace ar::app
