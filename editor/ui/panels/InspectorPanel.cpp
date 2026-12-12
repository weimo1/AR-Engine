#include "editor/ui/panels/InspectorPanel.h"

#include "editor/MaterialProperties.h"
#include "editor/core/commands/MaterialCommands.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "editor/core/commands/TransformCommands.h"

#include <array>
#include <cstdio>
#include <string>
#include <utility>
#include <variant>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {

void InspectorPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    if (!ctx.prefs.panels.inspector) {
        return;
    }
    if (ImGui::Begin("Inspector", &ctx.prefs.panels.inspector)) {
        ImGui::SeparatorText("Selected Node");
        if (input.selectedNodeDetails) {
            const auto& node = *input.selectedNodeDetails;
            const std::string safeName = sanitizeDisplayUtf8(node.name, 120u);
            if (m_nodeRenameTargetId != node.id || m_nodeRenameLastSynced != safeName) {
                m_nodeRenameTargetId = node.id;
                m_nodeRenameLastSynced = safeName;
                std::snprintf(
                    m_nodeRenameBuf.data(), m_nodeRenameBuf.size(), "%s", safeName.c_str());
            }
            ImGui::Text(
                "ID: %llu  |  Parent: %llu",
                static_cast<unsigned long long>(node.id),
                static_cast<unsigned long long>(node.parentId));
            ImGui::SetNextItemWidth(-1.F);
            const bool renameSubmitted = ImGui::InputTextWithHint(
                "##node_name",
                "(unnamed)",
                m_nodeRenameBuf.data(),
                m_nodeRenameBuf.size(),
                ImGuiInputTextFlags_EnterReturnsTrue);
            if (renameSubmitted || ImGui::IsItemDeactivatedAfterEdit()) {
                const std::string nextName = sanitizeDisplayUtf8(m_nodeRenameBuf.data(), 120u);
                if (nextName != safeName) {
                    actions.requestedNodeRename = EditorNodeRenameRequest{node.id, nextName};
                    m_nodeRenameLastSynced = nextName;
                }
            }
            if (ImGui::SmallButton("Focus")) {
                actions.requestedFocusNode = node.id;
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Duplicate")) {
                actions.requestedDuplicateNode = node.id;
            }
            ImGui::SameLine();
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58F, 0.22F, 0.22F, 0.90F));
            if (ImGui::SmallButton("Delete")) {
                actions.requestedDeleteNode = node.id;
            }
            ImGui::PopStyleColor();
            if (node.parentId != scene::kNoParent) {
                ImGui::SameLine();
                if (ImGui::SmallButton("Unparent")) {
                    actions.requestedNodeReparent =
                        EditorNodeReparentRequest{node.id, scene::kNoParent};
                }
            }

            const scene::Transform currentTransform{node.position, node.rotation, node.scale};
            scene::Transform editTransform = currentTransform;
            std::array<float, 3> eulerDeg = quaternionToEulerDegrees(editTransform.rotation);
            bool transformChanged = false;
            bool transformDeactivated = false;
            if (ImGui::DragFloat3("Position", editTransform.position.data(), 0.05F)) {
                transformChanged = true;
            }
            transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
            if (ImGui::DragFloat3("Rotation (deg)", eulerDeg.data(), 0.5F)) {
                editTransform.rotation = eulerDegreesToQuaternion(eulerDeg);
                transformChanged = true;
            }
            transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
            if (ImGui::DragFloat3("Scale", editTransform.scale.data(), 0.02F, 0.01F, 1000.F)) {
                transformChanged = true;
            }
            transformDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
            if (transformChanged) {
                const std::uint64_t gen = node.sceneGeneration;
                const std::uint64_t objId = node.id;
                const std::string key = "inspector_transform_" + std::to_string(objId);
                if (!ctx.commands.hasActivePreview() || m_activePreviewKey != key) {
                    m_activePreviewKey = key;
                    m_previewInitialTransform = currentTransform;
                }
                const scene::Transform initialTransform = m_previewInitialTransform;
                PreviewTransaction tx{};
                tx.key = key;
                tx.sceneGeneration = gen;
                tx.applyLatest = [gen, objId, editTransform](
                                     CommandEnv& env) -> std::expected<void, core::Error> {
                    const auto cur = env.backend.findSceneNode(objId);
                    if (!cur) {
                        return {};
                    }
                    runtime::TransformEditRequest req{};
                    req.sceneGeneration = gen;
                    req.objectId = objId;
                    req.position = editTransform.position;
                    req.rotation = editTransform.rotation;
                    req.scale = editTransform.scale;
                    auto res = env.backend.updateNodeTransform(req);
                    if (!res) {
                        return std::unexpected(res.error());
                    }
                    return {};
                };
                tx.revertToInitial = [gen, objId, initialTransform](
                                         CommandEnv& env) -> std::expected<void, core::Error> {
                    const auto cur = env.backend.findSceneNode(objId);
                    if (!cur) {
                        return {};
                    }
                    runtime::TransformEditRequest req{};
                    req.sceneGeneration = gen;
                    req.objectId = objId;
                    req.position = initialTransform.position;
                    req.rotation = initialTransform.rotation;
                    req.scale = initialTransform.scale;
                    auto res = env.backend.updateNodeTransform(req);
                    if (!res) {
                        return std::unexpected(res.error());
                    }
                    return {};
                };
                tx.buildCommitCommand = [gen, objId, initialTransform, editTransform]() {
                    return std::make_unique<TransformEditCmd>(
                        gen, objId, initialTransform, editTransform, "Edit Transform");
                };
                ctx.commands.updatePreview(std::move(tx));
            }
            if (transformDeactivated) {
                m_activePreviewKey.clear();
                ctx.commands.requestCommitPreview();
            }
            if (node.hasMesh) {
                const std::string safeAsset = sanitizeDisplayUtf8(node.meshAsset, 160u);
                ImGui::Text("Mesh: %s", safeAsset.c_str());
                bool visible = node.visible;
                bool castShadows = node.castShadows;
                bool visChanged = false;
                visChanged |= ImGui::Checkbox("Visible", &visible);
                ImGui::SameLine();
                visChanged |= ImGui::Checkbox("Cast Shadows", &castShadows);
                if (visChanged) {
                    ctx.commands.enqueue(
                        std::make_unique<VisibilityEditCmd>(
                            node.sceneGeneration,
                            node.id,
                            node.visible,
                            node.castShadows,
                            visible,
                            castShadows));
                }
            } else {
                ImGui::TextDisabled("Component: Group / Transform Only");
            }
        } else {
            ImGui::TextDisabled("No node selected (click an item in Hierarchy)");
        }

        if (input.selectedMaterial) {
            const auto& mat = *input.selectedMaterial;
            ImGui::SeparatorText("Material Inspector");
            ImGui::Text(
                "Material #%u | %s (%u inst)",
                mat.materialId,
                mat.isInstanceOverride ? "Instance Override" : "Shared Material",
                mat.affectedInstanceCount);
            ImGui::TextDisabled(
                "Maps: Normal=%s | Emissive=%s | AO=%s",
                mat.hasNormalTexture ? "Yes" : "No",
                mat.hasEmissiveTexture ? "Yes" : "No",
                mat.hasOcclusionTexture ? "Yes" : "No");
            int scopeIdx =
                m_materialEditScope == runtime::MaterialEditScope::InstanceOverride ? 1 : 0;
            if (ImGui::RadioButton("Edit Shared", &scopeIdx, 0)) {
                m_materialEditScope = runtime::MaterialEditScope::SharedMaterial;
            }
            ImGui::SameLine();
            if (ImGui::RadioButton("Override Instance", &scopeIdx, 1)) {
                m_materialEditScope = runtime::MaterialEditScope::InstanceOverride;
            }
            if (mat.isInstanceOverride && ImGui::SmallButton("Restore Shared Material")) {
                ctx.commands.requestCommitPreview();
                ctx.commands.enqueue(
                    std::make_unique<MaterialEditCmd>(
                        mat.sceneGeneration,
                        mat.objectId,
                        mat.materialId,
                        runtime::MaterialEditScope::RestoreShared,
                        mat.parameters,
                        mat.parameters,
                        "Restore Shared Material",
                        true));
            }
            const runtime::MaterialParameters& params = mat.parameters;
            for (const auto& prop : kMaterialProperties) {
                MaterialFieldValue value = readMaterialField(params, prop.field);
                bool propChanged = false;
                bool singleStep = false;
                const bool disableCutoff =
                    (prop.field == MaterialField::AlphaCutoff &&
                     params.alphaMode == scene::AlphaMode::Opaque);
                if (disableCutoff) {
                    ImGui::BeginDisabled();
                }
                switch (prop.widget) {
                case PropertyWidgetKind::ColorRgba: {
                    auto color = std::get<std::array<float, 4>>(value);
                    if (ImGui::ColorEdit4(prop.label.data(), color.data())) {
                        value = color;
                        propChanged = true;
                    }
                    break;
                }
                case PropertyWidgetKind::ColorRgbHdr: {
                    auto color = std::get<std::array<float, 3>>(value);
                    if (ImGui::ColorEdit3(
                            prop.label.data(),
                            color.data(),
                            ImGuiColorEditFlags_HDR | ImGuiColorEditFlags_Float)) {
                        value = color;
                        propChanged = true;
                    }
                    break;
                }
                case PropertyWidgetKind::FloatSlider: {
                    float scalar = std::get<float>(value);
                    if (ImGui::SliderFloat(
                            prop.label.data(), &scalar, prop.minValue, prop.maxValue)) {
                        value = scalar;
                        propChanged = true;
                    }
                    break;
                }
                case PropertyWidgetKind::BoolCheckbox: {
                    bool flag = std::get<bool>(value);
                    if (ImGui::Checkbox(prop.label.data(), &flag)) {
                        value = flag;
                        propChanged = true;
                        singleStep = true;
                    }
                    break;
                }
                case PropertyWidgetKind::AlphaModeCombo: {
                    int modeIdx =
                        (std::get<scene::AlphaMode>(value) == scene::AlphaMode::Mask) ? 1 : 0;
                    if (ImGui::Combo(prop.label.data(), &modeIdx, "Opaque\0Mask\0")) {
                        value = (modeIdx == 1) ? scene::AlphaMode::Mask : scene::AlphaMode::Opaque;
                        propChanged = true;
                        singleStep = true;
                    }
                    break;
                }
                case PropertyWidgetKind::Vec2Drag: {
                    auto v2 = std::get<std::array<float, 2>>(value);
                    if (ImGui::DragFloat2(
                            prop.label.data(),
                            v2.data(),
                            prop.step,
                            prop.minValue,
                            prop.maxValue,
                            "%.2f")) {
                        value = v2;
                        propChanged = true;
                    }
                    break;
                }
                }
                if (disableCutoff) {
                    ImGui::EndDisabled();
                }
                if (propChanged) {
                    const runtime::MaterialParameters nextParams =
                        writeMaterialField(params, prop.field, value);
                    const auto scope = m_materialEditScope;
                    if (singleStep) {
                        ctx.commands.enqueue(
                            std::make_unique<MaterialEditCmd>(
                                mat.sceneGeneration,
                                mat.objectId,
                                mat.materialId,
                                scope,
                                params,
                                nextParams,
                                std::string(prop.label),
                                mat.isInstanceOverride));
                    } else {
                        const std::string key =
                            "mat_" + std::to_string(mat.objectId) + "_" + std::string(prop.key);
                        if (!ctx.commands.hasActivePreview() || m_activePreviewKey != key) {
                            m_activePreviewKey = key;
                            m_previewInitialMaterial = params;
                            m_previewWasInstanceOverride = mat.isInstanceOverride;
                        }
                        const runtime::MaterialParameters initialParams = m_previewInitialMaterial;
                        const bool wasOverride = m_previewWasInstanceOverride;
                        auto initial = mat;
                        initial.parameters = initialParams;
                        initial.isInstanceOverride = wasOverride;
                        auto tx = makeMaterialPreview(
                            initial, scope, nextParams, key, std::string(prop.label));
                        ctx.commands.updatePreview(std::move(tx));
                    }
                }
                if (!singleStep && ImGui::IsItemDeactivatedAfterEdit()) {
                    m_activePreviewKey.clear();
                    ctx.commands.requestCommitPreview();
                }
            }
        }
    }
    ImGui::End();
}

} // namespace ar::app
