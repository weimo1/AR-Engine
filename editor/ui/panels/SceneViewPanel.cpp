#include "runtime/PresentationTypes.h"
#include "editor/ui/panels/SceneViewPanel.h"

#include "editor/core/commands/TransformCommands.h"
#include "editor/ui/viewport/ViewportToolbar.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <optional>
#include <utility>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#include <ImGuizmo.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {
namespace {

std::array<float, 3> computeDefaultSpawnPosition(const render::StaticCamera& cam) {
    const auto ray = buildCameraRay(cam, 1280.F, 720.F, 0.5F, 0.5F);
    if (ray) {
        return {
            ray->origin[0] + ray->direction[0] * 3.0F,
            std::max(0.34F, ray->origin[1] + ray->direction[1] * 3.0F),
            ray->origin[2] + ray->direction[2] * 3.0F};
    }
    return {0.F, 0.5F, 0.F};
}

} // namespace

void SceneViewPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    const auto cancelGesture = [&]() {
        if (ctx.activeGizmoDrag) {
            ctx.commands.requestCancelPreview();
            ctx.activeGizmoDrag.reset();
            m_suppressUntilRelease = ImGui::IsMouseDown(ImGuiMouseButton_Left);
        }
        ImGuizmo::Enable(false);
    };
    if (!input.windowInput.focused) {
        cancelGesture();
    }
    if (!ctx.prefs.panels.sceneView) {
        cancelGesture();
        return;
    }
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.F, 0.F));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.F, 0.F));
    const bool open = ImGui::Begin("Scene View", &ctx.prefs.panels.sceneView);
    ImGui::PopStyleVar(2);
    if (open) {
        const float fullAvailW = ImGui::GetContentRegionAvail().x;
        const ViewportToolbarResult toolbar =
            drawViewportToolbar(ctx, input, actions, m_viewFilterBuf, fullAvailW);

        // Compute the true 3D image rect AFTER the toolbar & context strip so picking, camera,
        // ImGuizmo::SetRect, asset drag-drop, DPI scaling, and resize all share one exact rect.
        const ImVec2 contentPos = ImGui::GetCursorScreenPos();
        const ImVec2 contentSize = ImGui::GetContentRegionAvail();
        actions.sceneViewRect =
            runtime::ViewportRect{contentPos.x, contentPos.y, contentSize.x, contentSize.y};
        actions.requestedViewport =
            runtime::computeViewportRenderExtent(actions.sceneViewRect, ctx.fbScaleX, ctx.fbScaleY);

        if (input.viewport.available && input.viewport.texture.valid() && contentSize.x > 0.F &&
            contentSize.y > 0.F) {
            const auto texId =
                static_cast<ImTextureID>(runtime::packOverlayTextureId(input.viewport.texture));
            ImGui::Image(ImTextureRef(texId), contentSize);
            const bool imageHovered = ImGui::IsItemHovered();
            const ImVec2 mousePos = ImGui::GetMousePos();
            const bool mouseOverProfiler =
                isPointInViewportProfilerOverlay(ctx, input, contentPos, contentSize, mousePos);

            // Attach the drag-drop target IMMEDIATELY after ImGui::Image so ImGui's LastItem is
            // unambiguously the 3D scene image, while still rejecting drops over toolbar/HUD.
            if (!toolbar.hoveredOrActive && !mouseOverProfiler && ImGui::BeginDragDropTarget()) {
                if (const ImGuiPayload* payload = ImGui::AcceptDragDropPayload("AR_ASSET_MESH")) {
                    const char* relStr = static_cast<const char*>(payload->Data);
                    if (relStr != nullptr && relStr[0] != '\0') {
                        const ImVec2 dropMouse = ImGui::GetMousePos();
                        const float du = (dropMouse.x - contentPos.x) / contentSize.x;
                        const float dv = (dropMouse.y - contentPos.y) / contentSize.y;
                        const auto dropRay = buildCameraRay(
                            input.activeCamera, contentSize.x, contentSize.y, du, dv);
                        std::array<float, 3> spawnPos =
                            computeDefaultSpawnPosition(input.activeCamera);
                        if (dropRay) {
                            if (dropRay->direction[1] < -1e-4F) {
                                const float t = -dropRay->origin[1] / dropRay->direction[1];
                                if (t > 0.2F && t < 30.F) {
                                    spawnPos = {
                                        dropRay->origin[0] + dropRay->direction[0] * t,
                                        0.34F,
                                        dropRay->origin[2] + dropRay->direction[2] * t};
                                }
                            } else {
                                spawnPos = {
                                    dropRay->origin[0] + dropRay->direction[0] * 3.0F,
                                    std::max(
                                        0.34F, dropRay->origin[1] + dropRay->direction[1] * 3.0F),
                                    dropRay->origin[2] + dropRay->direction[2] * 3.0F};
                            }
                        }
                        EditorSpawnMeshRequest req{};
                        req.assetRef = std::filesystem::path(relStr);
                        req.name = req.assetRef.stem().string();
                        req.localTransform.position = spawnPos;
                        actions.requestedSpawnMesh = std::move(req);
                    }
                }
                ImGui::EndDragDropTarget();
            }

            const bool profilerOverlayHovered =
                drawViewportProfilerOverlay(ctx, input, contentPos, contentSize);
            const bool overlayBlocking =
                toolbar.hoveredOrActive || profilerOverlayHovered || mouseOverProfiler;
            ctx.sceneViewHovered = imageHovered && !overlayBlocking;

            // 3D Gizmo rendering & interaction + viewport Ray-OBB picking.
            const ImVec2 mouse = ImGui::GetMousePos();
            const float u = (mouse.x - contentPos.x) / contentSize.x;
            const float v = (mouse.y - contentPos.y) / contentSize.y;
            const auto mouseRay =
                buildCameraRay(input.activeCamera, contentSize.x, contentSize.y, u, v);

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                m_suppressUntilRelease = false;
            }
            if (!ctx.activeGizmoDrag && ImGuizmo::IsUsing()) {
                ImGuizmo::Enable(false);
                m_suppressUntilRelease = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            }
            if (ctx.activeGizmoDrag &&
                (!ctx.prefs.panels.showGizmo || !input.selectedNodeDetails ||
                 input.selectedNodeDetails->id != ctx.activeGizmoDrag->objectId ||
                 input.selectedNodeDetails->sceneGeneration !=
                     ctx.activeGizmoDrag->sceneGeneration)) {
                ImGuizmo::Enable(false);
                ctx.commands.requestCancelPreview();
                ctx.activeGizmoDrag.reset();
                m_suppressUntilRelease = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            }

            bool gizmoHovered = false;
            if (ctx.prefs.panels.showGizmo && input.selectedNodeDetails) {
                const auto& node = *input.selectedNodeDetails;
                const auto matrices =
                    buildGizmoCameraMatrices(input.activeCamera, contentSize.x, contentSize.y);
                auto world = ctx.activeGizmoDrag ? ctx.activeGizmoDrag->manipulatedWorldMatrix
                                                 : node.worldMatrix;
                const GizmoMode mode =
                    ctx.activeGizmoDrag ? ctx.activeGizmoDrag->mode : ctx.gizmoMode;
                const auto interaction = drawSceneGizmo(
                    matrices,
                    mode,
                    actions.sceneViewRect,
                    world,
                    !m_suppressUntilRelease && input.windowInput.focused && !ctx.currentlyRoaming &&
                        (ctx.sceneViewHovered || ctx.activeGizmoDrag.has_value()) &&
                        (!overlayBlocking || ctx.activeGizmoDrag.has_value()) &&
                        !ImGui::GetIO().WantTextInput);
                const bool usingGizmo = interaction.usingGizmo;
                gizmoHovered = interaction.hovered || usingGizmo;
                if (usingGizmo && !ctx.activeGizmoDrag) {
                    ctx.activeGizmoDrag = GizmoDragState{
                        mode,
                        node.sceneGeneration,
                        node.id,
                        {node.position, node.rotation, node.scale},
                        node.parentWorldMatrix,
                        node.worldMatrix};
                }
                if (interaction.changed && ctx.activeGizmoDrag) {
                    if (auto nextLocal = localTransformFromGizmo(
                            mode,
                            ctx.activeGizmoDrag->startLocalTransform,
                            ctx.activeGizmoDrag->parentWorldMatrix,
                            world)) {
                        ctx.activeGizmoDrag->manipulatedWorldMatrix = world;
                        const scene::Transform initialLocal =
                            ctx.activeGizmoDrag->startLocalTransform;
                        const scene::Transform targetLocal = *nextLocal;
                        const std::uint64_t gen = node.sceneGeneration;
                        const std::uint64_t objId = node.id;
                        PreviewTransaction tx{};
                        tx.key = "gizmo_transform_" + std::to_string(objId);
                        tx.sceneGeneration = gen;
                        tx.applyLatest = [gen, objId, targetLocal](
                                             CommandEnv& env) -> std::expected<void, core::Error> {
                            const auto cur = env.queries.findSceneNode(objId);
                            if (!cur) {
                                return {};
                            }
                            runtime::TransformEditRequest req{};
                            req.sceneGeneration = gen;
                            req.objectId = objId;
                            req.position = targetLocal.position;
                            req.rotation = targetLocal.rotation;
                            req.scale = targetLocal.scale;
                            auto res = env.nodes.updateNodeTransform(req);
                            if (!res) {
                                return std::unexpected(res.error());
                            }
                            return {};
                        };
                        tx.revertToInitial =
                            [gen, objId, initialLocal](
                                CommandEnv& env) -> std::expected<void, core::Error> {
                            const auto cur = env.queries.findSceneNode(objId);
                            if (!cur) {
                                return {};
                            }
                            runtime::TransformEditRequest req{};
                            req.sceneGeneration = gen;
                            req.objectId = objId;
                            req.position = initialLocal.position;
                            req.rotation = initialLocal.rotation;
                            req.scale = initialLocal.scale;
                            auto res = env.nodes.updateNodeTransform(req);
                            if (!res) {
                                return std::unexpected(res.error());
                            }
                            return {};
                        };
                        tx.buildCommitCommand = [gen, objId, initialLocal, targetLocal]() {
                            return std::make_unique<TransformEditCmd>(
                                gen, objId, initialLocal, targetLocal, "Gizmo Transform");
                        };
                        ctx.commands.updatePreview(std::move(tx));
                    } else {
                        ctx.statusOk = false;
                        ctx.statusMessage =
                            "Gizmo transform rejected: singular parent or non-TRS shear";
                    }
                }
                if (ctx.activeGizmoDrag && !usingGizmo) {
                    ctx.activeGizmoDrag.reset();
                    ctx.commands.requestCommitPreview();
                }
            } else {
                ImGuizmo::Enable(false);
            }

            // Viewport left-click picking when not dragging gizmo, roaming, or interacting with
            // toolbar/popups/overlays.
            if (!ctx.activeGizmoDrag && !gizmoHovered && ctx.sceneViewHovered && !overlayBlocking &&
                !ctx.currentlyRoaming && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && mouseRay) {
                actions.requestedPickRay = *mouseRay;
            }
        } else {
            cancelGesture();
            if (contentSize.x <= 0.F || contentSize.y <= 0.F) {
                ImGui::TextDisabled("Viewport collapsed");
            } else {
                ImGui::TextDisabled("Preparing offscreen viewport...");
            }
            ctx.sceneViewHovered = ImGui::IsWindowHovered() && !toolbar.hoveredOrActive;
        }
    } else {
        cancelGesture();
    }
    ImGui::End();
}

} // namespace ar::app
