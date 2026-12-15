#include "runtime/PresentationTypes.h"
#include "editor/ui/panels/SceneViewPanel.h"

#include "editor/core/commands/TransformCommands.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <utility>
#include <vector>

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
    const bool open = ImGui::Begin("Scene View", &ctx.prefs.panels.sceneView);
    ImGui::PopStyleVar();
    if (open) {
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
            ctx.sceneViewHovered = ImGui::IsItemHovered();

            if (ImGui::BeginDragDropTarget()) {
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

            // Floating Gizmo mode toolbar at top-right of Scene View.
            bool toolbarHovered = false;
            const float toolbarX =
                std::max(contentPos.x + 8.F, contentPos.x + contentSize.x - 220.F);
            ImGui::SetCursorScreenPos(ImVec2(toolbarX, contentPos.y + 8.F));
            const auto drawModeBtn = [&](const char* label, GizmoMode mode) {
                const bool active = (ctx.gizmoMode == mode);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.92F));
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.14F, 0.16F, 0.20F, 0.80F));
                }
                if (ImGui::SmallButton(label) && !ctx.activeGizmoDrag) {
                    ctx.gizmoMode = mode;
                }
                toolbarHovered |= ImGui::IsItemHovered();
                ImGui::PopStyleColor();
            };
            drawModeBtn("Move (W)", GizmoMode::Translate);
            ImGui::SameLine(0.F, 4.F);
            drawModeBtn("Rotate (E)", GizmoMode::Rotate);
            ImGui::SameLine(0.F, 4.F);
            drawModeBtn("Scale (R)", GizmoMode::Scale);

            // Compact non-intrusive Profiler overlay at top-left of Scene View.
            if (ctx.prefs.panels.profilerOverlay && contentSize.x >= 240.F &&
                contentSize.y >= 80.F) {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                const bool expanded = ctx.prefs.panels.profilerExpanded;
                const bool compactCard = contentSize.x < 520.F;
                const float cardW = expanded ? 276.F : (compactCard ? 228.F : 264.F);
                float cardH = compactCard ? 54.F : 46.F;

                struct NamedPassMs {
                    std::string name;
                    double ms;
                };
                std::vector<NamedPassMs> topPasses;
                if (expanded && input.frameProfile.available &&
                    !input.frameProfile.passes.empty()) {
                    for (const auto& pass : input.frameProfile.passes) {
                        if (pass.gpuMs.has_value() && std::isfinite(*pass.gpuMs)) {
                            std::string label = pass.label;
                            if (pass.occurrence > 0u) {
                                label += " #" + std::to_string(pass.occurrence);
                            }
                            topPasses.push_back(NamedPassMs{std::move(label), *pass.gpuMs});
                        }
                    }
                    std::ranges::sort(
                        topPasses, [](const auto& a, const auto& b) { return a.ms > b.ms; });
                    if (topPasses.size() > 3u) {
                        topPasses.resize(3u);
                    }
                } else if (expanded && input.gpuTimings.available) {
                    const auto pushIf = [&](const char* name, const std::optional<double>& value) {
                        if (value.has_value() && std::isfinite(*value)) {
                            topPasses.push_back(NamedPassMs{name, *value});
                        }
                    };
                    pushIf("Shadow", input.gpuTimings.shadowMs);
                    pushIf("Cull", input.gpuTimings.cullMs);
                    pushIf("GBuffer", input.gpuTimings.geometryMs);
                    pushIf("Lighting", input.gpuTimings.lightingMs);
                    pushIf("Skybox", input.gpuTimings.skyboxMs);
                    pushIf("Display", input.gpuTimings.displayMs);
                    pushIf("Overlay", input.gpuTimings.overlayMs);
                    std::ranges::sort(
                        topPasses, [](const auto& a, const auto& b) { return a.ms > b.ms; });
                    if (topPasses.size() > 3u) {
                        topPasses.resize(3u);
                    }
                }
                if (expanded) {
                    cardH = 114.F +
                            static_cast<float>(std::max<std::size_t>(topPasses.size(), 1u)) * 16.F;
                }

                const ImVec2 cardMin(contentPos.x + 10.F, contentPos.y + 10.F);
                const ImVec2 cardMax(cardMin.x + cardW, cardMin.y + cardH);
                dl->AddRectFilled(cardMin, cardMax, IM_COL32(14, 17, 22, 188), 5.F);
                dl->AddRect(cardMin, cardMax, IM_COL32(72, 84, 102, 160), 5.F);

                const double fps = ctx.smoothedFrameSeconds > 1e-5
                                       ? (1.0 / ctx.smoothedFrameSeconds)
                                       : (input.deltaSeconds > 1e-5F
                                              ? (1.0 / static_cast<double>(input.deltaSeconds))
                                              : 0.0);
                char line1[128]{};
                std::snprintf(
                    line1,
                    sizeof(line1),
                    "%.1f FPS | %ux%u",
                    fps,
                    input.viewport.width,
                    input.viewport.height);
                char gpuBuf[48]{};
                if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                    std::snprintf(gpuBuf, sizeof(gpuBuf), "%.2f ms", *input.gpuTimings.totalGpuMs);
                } else if (input.gpuTimings.available) {
                    std::snprintf(gpuBuf, sizeof(gpuBuf), "waiting");
                } else {
                    std::snprintf(gpuBuf, sizeof(gpuBuf), "n/a");
                }
                char line2[128]{};
                std::snprintf(
                    line2, sizeof(line2), "CPU %.2f ms | GPU %s", input.appFrameMs, gpuBuf);

                dl->AddText(
                    ImVec2(cardMin.x + 8.F, cardMin.y + 6.F), IM_COL32(235, 240, 248, 245), line1);
                dl->AddText(
                    ImVec2(cardMin.x + 8.F, cardMin.y + 24.F), IM_COL32(182, 206, 232, 235), line2);

                ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 26.F, cardMin.y + 5.F));
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.22F, 0.29F, 0.85F));
                if (ImGui::SmallButton(expanded ? "-##prof" : "+##prof")) {
                    ctx.prefs.panels.profilerExpanded = !expanded;
                }
                toolbarHovered |= ImGui::IsItemHovered();
                ImGui::PopStyleColor();

                if (expanded) {
                    char frameLine[96]{};
                    if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
                        std::snprintf(
                            frameLine,
                            sizeof(frameLine),
                            "GPU Frame #%llu",
                            static_cast<unsigned long long>(input.gpuTimings.frameNumber));
                    } else {
                        std::snprintf(frameLine, sizeof(frameLine), "GPU Frame: waiting...");
                    }
                    dl->AddText(
                        ImVec2(cardMin.x + 8.F, cardMin.y + 44.F),
                        IM_COL32(150, 168, 192, 220),
                        frameLine);

                    ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 62.F, cardMin.y + 42.F));
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20F, 0.28F, 0.40F, 0.85F));
                    if (ImGui::SmallButton("Details##prof")) {
                        ctx.prefs.panels.rendererInfo = !ctx.prefs.panels.rendererInfo;
                    }
                    toolbarHovered |= ImGui::IsItemHovered();
                    ImGui::PopStyleColor();

                    const ImVec2 graphMin(cardMin.x + 8.F, cardMin.y + 62.F);
                    const ImVec2 graphMax(cardMax.x - 8.F, cardMin.y + 102.F);
                    dl->AddRectFilled(graphMin, graphMax, IM_COL32(10, 12, 16, 175), 3.F);
                    float maxMs = 16.67F;
                    for (float v : ctx.gpuHistory) {
                        maxMs = std::max(maxMs, v);
                    }
                    const float graphW = graphMax.x - graphMin.x;
                    const float graphH = graphMax.y - graphMin.y;
                    ImVec2 prevPt{};
                    bool hasPrev = false;
                    for (std::size_t i = 0u; i < kEditorTimingHistoryLength; ++i) {
                        const std::size_t idx =
                            (ctx.gpuHistoryOffset + i) % kEditorTimingHistoryLength;
                        const float val = ctx.gpuHistory[idx];
                        const float t = static_cast<float>(i) /
                                        static_cast<float>(kEditorTimingHistoryLength - 1u);
                        const float normY = std::clamp(val / maxMs, 0.F, 1.F);
                        const ImVec2 pt(
                            graphMin.x + t * graphW, graphMax.y - normY * (graphH - 4.F) - 2.F);
                        if (hasPrev) {
                            dl->AddLine(prevPt, pt, IM_COL32(95, 198, 245, 235), 1.4F);
                        }
                        prevPt = pt;
                        hasPrev = true;
                    }

                    float passY = cardMin.y + 108.F;
                    if (topPasses.empty()) {
                        dl->AddText(
                            ImVec2(cardMin.x + 8.F, passY),
                            IM_COL32(150, 160, 174, 210),
                            "Top Passes: waiting for GPU timestamps");
                    } else {
                        for (const auto& pass : topPasses) {
                            char passLine[128]{};
                            std::snprintf(
                                passLine,
                                sizeof(passLine),
                                "%.2f ms  %s",
                                pass.ms,
                                pass.name.c_str());
                            dl->AddText(
                                ImVec2(cardMin.x + 8.F, passY),
                                IM_COL32(212, 224, 240, 235),
                                passLine);
                            passY += 16.F;
                        }
                    }
                }
            }

            // 3D Gizmo rendering & interaction + viewport Ray-OBB picking.
            const ImVec2 mouse = ImGui::GetMousePos();
            const float u = (mouse.x - contentPos.x) / contentSize.x;
            const float v = (mouse.y - contentPos.y) / contentSize.y;
            const auto mouseRay =
                buildCameraRay(input.activeCamera, contentSize.x, contentSize.y, u, v);

            if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                m_suppressUntilRelease = false;
            }
            // Esc is handled by the shell after drawing. Its cleared gesture must also cancel
            // ImGuizmo's internal drag before it is allowed to see another held mouse frame.
            if (!ctx.activeGizmoDrag && ImGuizmo::IsUsing()) {
                ImGuizmo::Enable(false);
                m_suppressUntilRelease = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            }
            if (ctx.activeGizmoDrag &&
                (!input.selectedNodeDetails ||
                 input.selectedNodeDetails->id != ctx.activeGizmoDrag->objectId ||
                 input.selectedNodeDetails->sceneGeneration !=
                     ctx.activeGizmoDrag->sceneGeneration)) {
                ImGuizmo::Enable(false);
                ctx.commands.requestCancelPreview();
                ctx.activeGizmoDrag.reset();
                m_suppressUntilRelease = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            }

            bool gizmoHovered = false;
            if (input.selectedNodeDetails) {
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
                        (!toolbarHovered || ctx.activeGizmoDrag.has_value()) &&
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
                            const auto cur = env.backend.findSceneNode(objId);
                            if (!cur) {
                                return {};
                            }
                            runtime::TransformEditRequest req{};
                            req.sceneGeneration = gen;
                            req.objectId = objId;
                            req.position = targetLocal.position;
                            req.rotation = targetLocal.rotation;
                            req.scale = targetLocal.scale;
                            auto res = env.backend.updateNodeTransform(req);
                            if (!res) {
                                return std::unexpected(res.error());
                            }
                            return {};
                        };
                        tx.revertToInitial =
                            [gen, objId, initialLocal](
                                CommandEnv& env) -> std::expected<void, core::Error> {
                            const auto cur = env.backend.findSceneNode(objId);
                            if (!cur) {
                                return {};
                            }
                            runtime::TransformEditRequest req{};
                            req.sceneGeneration = gen;
                            req.objectId = objId;
                            req.position = initialLocal.position;
                            req.rotation = initialLocal.rotation;
                            req.scale = initialLocal.scale;
                            auto res = env.backend.updateNodeTransform(req);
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

            // Viewport left-click picking when not dragging gizmo or roaming.
            if (!ctx.activeGizmoDrag && !gizmoHovered && ctx.sceneViewHovered && !toolbarHovered &&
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
            ctx.sceneViewHovered = ImGui::IsWindowHovered();
        }
    } else {
        cancelGesture();
    }
    ImGui::End();
}

} // namespace ar::app
