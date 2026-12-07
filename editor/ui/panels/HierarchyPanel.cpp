#include "editor/ui/panels/HierarchyPanel.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {

void HierarchyPanel::ensureHierarchyTree(const runtime::SceneOutline& outline) {
    if (m_cachedTree.sceneGeneration == outline.sceneGeneration &&
        m_cachedTree.revision == outline.revision &&
        m_cachedTree.nodeCount == outline.nodes.size() && m_cachedTree.buildCount > 0u) {
        return;
    }
    m_cachedTree.sceneGeneration = outline.sceneGeneration;
    m_cachedTree.revision = outline.revision;
    m_cachedTree.nodeCount = outline.nodes.size();
    m_cachedTree.roots.clear();
    m_cachedTree.childrenByNodeIndex.assign(outline.nodes.size(), {});
    m_cachedTree.labels.clear();
    m_cachedTree.labels.reserve(outline.nodes.size());

    std::unordered_map<std::uint64_t, std::size_t> indexById;
    indexById.reserve(outline.nodes.size());
    for (std::size_t i = 0u; i < outline.nodes.size(); ++i) {
        indexById.emplace(outline.nodes[i].id, i);
    }
    for (std::size_t i = 0u; i < outline.nodes.size(); ++i) {
        const auto& node = outline.nodes[i];
        if (node.parentId == 0u) {
            m_cachedTree.roots.push_back(i);
        } else if (const auto parentIt = indexById.find(node.parentId);
                   parentIt != indexById.end()) {
            m_cachedTree.childrenByNodeIndex[parentIt->second].push_back(i);
        } else {
            m_cachedTree.roots.push_back(i);
        }
        std::string safeName;
        if (!node.name.empty()) {
            safeName = sanitizeDisplayUtf8(node.name, 96u);
        } else if (!node.assetName.empty()) {
            safeName =
                sanitizeDisplayUtf8(node.assetName, 80u) + " (#" + std::to_string(node.id) + ")";
        } else {
            safeName = "Node " + std::to_string(node.id);
        }
        const char* kindBadge = node.hasMesh ? (node.visible ? "[Mesh]" : "[Hidden]") : "[Group]";
        char labelBuf[256];
        std::snprintf(
            labelBuf,
            sizeof(labelBuf),
            "%s  %s###node_%llu",
            safeName.c_str(),
            kindBadge,
            static_cast<unsigned long long>(node.id));
        m_cachedTree.labels.emplace_back(labelBuf);
    }
    ++m_cachedTree.buildCount;
}

void HierarchyPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    if (!ctx.prefs.panels.hierarchy) {
        return;
    }
    const runtime::SceneOutline* outline = input.outline;
    if (ImGui::Begin("Hierarchy", &ctx.prefs.panels.hierarchy)) {
        if (outline == nullptr || outline->nodes.empty()) {
            ImGui::TextDisabled("No active scene nodes");
        } else {
            ImGui::TextDisabled(
                "Gen %llu | Rev %llu | %zu nodes",
                static_cast<unsigned long long>(outline->sceneGeneration),
                static_cast<unsigned long long>(outline->revision),
                outline->nodes.size());
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload =
                        ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                    if (payload->DataSize == sizeof(std::uint64_t)) {
                        const auto draggedId = *static_cast<const std::uint64_t*>(payload->Data);
                        actions.requestedNodeReparent =
                            EditorNodeReparentRequest{draggedId, scene::kNoParent};
                    }
                }
                ImGui::EndDragDropTarget();
            }
            ImGui::Separator();

            ensureHierarchyTree(*outline);

            m_stackScratch.clear();
            for (auto it = m_cachedTree.roots.rbegin(); it != m_cachedTree.roots.rend(); ++it) {
                m_stackScratch.push_back(HierarchyStackFrame{*it, false});
            }
            while (!m_stackScratch.empty()) {
                const HierarchyStackFrame current = m_stackScratch.back();
                m_stackScratch.pop_back();
                if (current.popTree) {
                    ImGui::TreePop();
                    continue;
                }
                const auto& node = outline->nodes[current.nodeIndex];
                const auto& kids = m_cachedTree.childrenByNodeIndex[current.nodeIndex];
                const bool hasChildren = !kids.empty();
                const bool selected = ctx.selection.valid() &&
                                      ctx.selection.sceneGeneration == outline->sceneGeneration &&
                                      ctx.selection.objectId == node.id;

                ImGuiTreeNodeFlags flags =
                    ImGuiTreeNodeFlags_OpenOnArrow | ImGuiTreeNodeFlags_OpenOnDoubleClick |
                    ImGuiTreeNodeFlags_SpanAvailWidth | ImGuiTreeNodeFlags_DefaultOpen;
                if (!hasChildren) {
                    flags |= ImGuiTreeNodeFlags_Leaf | ImGuiTreeNodeFlags_NoTreePushOnOpen;
                }
                if (selected) {
                    flags |= ImGuiTreeNodeFlags_Selected;
                }

                const bool opened =
                    ImGui::TreeNodeEx(m_cachedTree.labels[current.nodeIndex].c_str(), flags);
                if (ImGui::IsItemClicked() && !ImGui::IsItemToggledOpen()) {
                    ctx.selection = EditorSelection{outline->sceneGeneration, node.id};
                }
                if (ImGui::BeginDragDropSource()) {
                    const std::uint64_t payloadId = node.id;
                    ImGui::SetDragDropPayload("AR_HIERARCHY_NODE", &payloadId, sizeof(payloadId));
                    ImGui::Text("Reparent #%llu", static_cast<unsigned long long>(node.id));
                    ImGui::EndDragDropSource();
                }
                if (ImGui::BeginDragDropTarget()) {
                    if (const ImGuiPayload* payload =
                            ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                        if (payload->DataSize == sizeof(std::uint64_t)) {
                            const auto draggedId =
                                *static_cast<const std::uint64_t*>(payload->Data);
                            if (draggedId != node.id) {
                                actions.requestedNodeReparent =
                                    EditorNodeReparentRequest{draggedId, node.id};
                            }
                        }
                    }
                    ImGui::EndDragDropTarget();
                }
                if (ImGui::BeginPopupContextItem()) {
                    ctx.selection = EditorSelection{outline->sceneGeneration, node.id};
                    if (ImGui::MenuItem("Focus", "F")) {
                        actions.requestedFocusNode = node.id;
                    }
                    if (ImGui::MenuItem("Duplicate", "Ctrl+D")) {
                        actions.requestedDuplicateNode = node.id;
                    }
                    if (ImGui::MenuItem(
                            "Move to Root", nullptr, false, node.parentId != scene::kNoParent)) {
                        actions.requestedNodeReparent =
                            EditorNodeReparentRequest{node.id, scene::kNoParent};
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Delete", "Del")) {
                        actions.requestedDeleteNode = node.id;
                    }
                    ImGui::EndPopup();
                }
                if (hasChildren && opened) {
                    m_stackScratch.push_back(HierarchyStackFrame{current.nodeIndex, true});
                    for (auto it = kids.rbegin(); it != kids.rend(); ++it) {
                        m_stackScratch.push_back(HierarchyStackFrame{*it, false});
                    }
                }
            }

            const float remH = std::max(24.F, ImGui::GetContentRegionAvail().y);
            ImGui::Dummy(ImVec2(ImGui::GetContentRegionAvail().x, remH));
            if (ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload =
                        ImGui::AcceptDragDropPayload("AR_HIERARCHY_NODE")) {
                    if (payload->DataSize == sizeof(std::uint64_t)) {
                        const auto draggedId = *static_cast<const std::uint64_t*>(payload->Data);
                        actions.requestedNodeReparent =
                            EditorNodeReparentRequest{draggedId, scene::kNoParent};
                    }
                }
                ImGui::EndDragDropTarget();
            }
        }
    }
    ImGui::End();
}

} // namespace ar::app
