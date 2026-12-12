#include "editor/ui/panels/InspectorPanel.h"

#include "editor/MaterialProperties.h"
#include "editor/core/commands/MaterialCommands.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "editor/core/commands/TransformCommands.h"

#include <algorithm>
#include <array>
#include <cmath>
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
            } else if (!node.light) {
                ImGui::TextDisabled("Component: Group / Transform Only");
            }

            ImGui::SeparatorText("Local Light");
            if (!node.light) {
                if (ImGui::SmallButton("+ Add Point Light")) {
                    scene::LocalLight added{};
                    added.kind = scene::LocalLightKind::Point;
                    added.color = {1.F, 0.96F, 0.88F};
                    added.intensity = 30.F;
                    added.range = 10.F;
                    ctx.commands.requestCommitPreview();
                    ctx.commands.enqueue(
                        std::make_unique<LightEditCmd>(
                            node.sceneGeneration, node.id, std::nullopt, added, "Add Point Light"));
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("+ Add Spot Light")) {
                    scene::LocalLight added{};
                    added.kind = scene::LocalLightKind::Spot;
                    added.color = {1.F, 0.96F, 0.88F};
                    added.intensity = 60.F;
                    added.range = 12.F;
                    added.innerConeRadians = 0.34906585F;
                    added.outerConeRadians = 0.61086524F;
                    ctx.commands.requestCommitPreview();
                    ctx.commands.enqueue(
                        std::make_unique<LightEditCmd>(
                            node.sceneGeneration, node.id, std::nullopt, added, "Add Spot Light"));
                }
            } else {
                constexpr float kPi = 3.14159265358979323846F;
                constexpr float kRadToDeg = 180.F / kPi;
                constexpr float kDegToRad = kPi / 180.F;
                constexpr float kMinConeGapDeg = 0.5F;

                const scene::LocalLight currentLight = *node.light;
                scene::LocalLight editLight = currentLight;
                bool lightChanged = false;
                bool lightSingleStep = false;
                bool lightDeactivated = false;
                std::string propKey;
                std::string propLabel = "Edit Light";

                if (ImGui::Checkbox("Enabled##local_light", &editLight.enabled)) {
                    lightChanged = true;
                    lightSingleStep = true;
                    propLabel = "Toggle Light";
                }
                int kindIdx = (editLight.kind == scene::LocalLightKind::Spot) ? 1 : 0;
                if (ImGui::Combo("Type##local_light", &kindIdx, "Point\0Spot\0")) {
                    editLight.kind =
                        (kindIdx == 1) ? scene::LocalLightKind::Spot : scene::LocalLightKind::Point;
                    if (editLight.kind == scene::LocalLightKind::Spot &&
                        !(editLight.innerConeRadians < editLight.outerConeRadians &&
                          editLight.outerConeRadians <= 0.5F * kPi)) {
                        editLight.innerConeRadians = 0.34906585F;
                        editLight.outerConeRadians = 0.61086524F;
                    }
                    lightChanged = true;
                    lightSingleStep = true;
                    propLabel = "Change Light Type";
                }
                if (ImGui::ColorEdit3("Color##local_light", editLight.color.data())) {
                    for (float& c : editLight.color) {
                        c = std::max(0.F, c);
                    }
                    lightChanged = true;
                    propKey = "color";
                    propLabel = "Light Color";
                }
                lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

                if (ImGui::DragFloat(
                        "Intensity (cd)##local_light",
                        &editLight.intensity,
                        1.0F,
                        0.F,
                        100000.F,
                        "%.2f")) {
                    editLight.intensity = std::max(0.F, editLight.intensity);
                    lightChanged = true;
                    propKey = "intensity";
                    propLabel = "Light Intensity";
                }
                lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

                if (ImGui::DragFloat(
                        "Range (m)##local_light", &editLight.range, 0.1F, 0.05F, 1000.F, "%.2f")) {
                    editLight.range = std::max(0.05F, editLight.range);
                    lightChanged = true;
                    propKey = "range";
                    propLabel = "Light Range";
                }
                lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

                if (editLight.kind == scene::LocalLightKind::Spot) {
                    float innerDeg = std::clamp(
                        editLight.innerConeRadians * kRadToDeg, 0.F, 90.F - kMinConeGapDeg);
                    float outerDeg =
                        std::clamp(editLight.outerConeRadians * kRadToDeg, kMinConeGapDeg, 90.F);
                    if (innerDeg > outerDeg - kMinConeGapDeg) {
                        innerDeg = std::max(0.F, outerDeg - kMinConeGapDeg);
                    }
                    if (ImGui::SliderFloat(
                            "Inner Cone##local_light",
                            &innerDeg,
                            0.F,
                            90.F - kMinConeGapDeg,
                            "%.1f deg")) {
                        innerDeg = std::clamp(innerDeg, 0.F, 90.F - kMinConeGapDeg);
                        if (outerDeg < innerDeg + kMinConeGapDeg) {
                            outerDeg = std::min(90.F, innerDeg + kMinConeGapDeg);
                        }
                        editLight.innerConeRadians = innerDeg * kDegToRad;
                        editLight.outerConeRadians = std::min(0.5F * kPi, outerDeg * kDegToRad);
                        if (!(editLight.innerConeRadians < editLight.outerConeRadians)) {
                            editLight.innerConeRadians =
                                std::max(0.F, editLight.outerConeRadians - 1.0e-3F);
                        }
                        lightChanged = true;
                        propKey = "inner_cone";
                        propLabel = "Light Inner Cone";
                    }
                    lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

                    if (ImGui::SliderFloat(
                            "Outer Cone##local_light",
                            &outerDeg,
                            kMinConeGapDeg,
                            90.F,
                            "%.1f deg")) {
                        outerDeg = std::clamp(outerDeg, kMinConeGapDeg, 90.F);
                        if (innerDeg > outerDeg - kMinConeGapDeg) {
                            innerDeg = std::max(0.F, outerDeg - kMinConeGapDeg);
                        }
                        editLight.innerConeRadians = innerDeg * kDegToRad;
                        editLight.outerConeRadians = std::min(0.5F * kPi, outerDeg * kDegToRad);
                        if (!(editLight.innerConeRadians < editLight.outerConeRadians)) {
                            editLight.innerConeRadians =
                                std::max(0.F, editLight.outerConeRadians - 1.0e-3F);
                        }
                        lightChanged = true;
                        propKey = "outer_cone";
                        propLabel = "Light Outer Cone";
                    }
                    lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
                }

                const auto& m = node.worldMatrix;
                ImGui::TextDisabled("World Pos: (%.2f, %.2f, %.2f)", m[12], m[13], m[14]);
                if (editLight.kind == scene::LocalLightKind::Spot) {
                    float dx = -m[8];
                    float dy = -m[9];
                    float dz = -m[10];
                    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (len > 1.0e-6F) {
                        dx /= len;
                        dy /= len;
                        dz /= len;
                    } else {
                        dx = 0.F;
                        dy = 0.F;
                        dz = -1.F;
                    }
                    ImGui::TextDisabled("World Dir: (%.2f, %.2f, %.2f)", dx, dy, dz);
                }

                if (lightChanged) {
                    if (lightSingleStep) {
                        ctx.commands.requestCommitPreview();
                        ctx.commands.enqueue(
                            std::make_unique<LightEditCmd>(
                                node.sceneGeneration, node.id, currentLight, editLight, propLabel));
                    } else {
                        const std::string key = "light_" + std::to_string(node.id) + "_" + propKey;
                        if (!ctx.commands.hasActivePreview() || m_activePreviewKey != key) {
                            m_activePreviewKey = key;
                            m_previewInitialLight = currentLight;
                        }
                        ctx.commands.updatePreview(makeLightPreview(
                            node.sceneGeneration,
                            node.id,
                            m_previewInitialLight,
                            editLight,
                            key,
                            propLabel));
                    }
                }
                if (lightDeactivated) {
                    m_activePreviewKey.clear();
                    ctx.commands.requestCommitPreview();
                }

                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58F, 0.22F, 0.22F, 0.90F));
                if (ImGui::SmallButton("Remove Light")) {
                    ctx.commands.requestCommitPreview();
                    ctx.commands.enqueue(
                        std::make_unique<LightEditCmd>(
                            node.sceneGeneration,
                            node.id,
                            currentLight,
                            std::nullopt,
                            "Remove Local Light"));
                }
                ImGui::PopStyleColor();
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
                     params.alphaMode != scene::AlphaMode::Mask);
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
                    const auto curMode = std::get<scene::AlphaMode>(value);
                    int modeIdx = static_cast<int>(curMode);
                    if (modeIdx < 0 || modeIdx > 2) {
                        modeIdx = 0;
                    }
                    if (ImGui::Combo(prop.label.data(), &modeIdx, "Opaque\0Mask\0Blend\0")) {
                        value = static_cast<scene::AlphaMode>(modeIdx);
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
            if (params.alphaMode == scene::AlphaMode::Blend) {
                float opacity = params.baseColorFactor[3];
                if (ImGui::SliderFloat("Base Opacity", &opacity, 0.0F, 1.0F, "%.2f")) {
                    runtime::MaterialParameters nextParams = params;
                    nextParams.baseColorFactor[3] = std::clamp(opacity, 0.0F, 1.0F);
                    const auto scope = m_materialEditScope;
                    const std::string key = "mat_" + std::to_string(mat.objectId) + "_base_opacity";
                    if (!ctx.commands.hasActivePreview() || m_activePreviewKey != key) {
                        m_activePreviewKey = key;
                        m_previewInitialMaterial = params;
                        m_previewWasInstanceOverride = mat.isInstanceOverride;
                    }
                    auto initial = mat;
                    initial.parameters = m_previewInitialMaterial;
                    initial.isInstanceOverride = m_previewWasInstanceOverride;
                    auto tx = makeMaterialPreview(initial, scope, nextParams, key, "Base Opacity");
                    ctx.commands.updatePreview(std::move(tx));
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    m_activePreviewKey.clear();
                    ctx.commands.requestCommitPreview();
                }
                ImGui::TextDisabled(
                    "Transparent meshes receive shadows; directional shadow casting is disabled.");
            }
        }
    }
    ImGui::End();
}

} // namespace ar::app
