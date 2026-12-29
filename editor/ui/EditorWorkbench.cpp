#include "runtime/PresentationTypes.h"
#include "editor/ui/EditorWorkbench.h"
#include "editor/ui/viewport/ViewModeMenu.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <filesystem>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#include <imgui_internal.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {

void EditorWorkbench::buildDefaultDockLayout(
    unsigned int dockspaceId,
    float width,
    float height,
    bool loadedIniFromDisk,
    EditorPreferences& prefs) {
    const auto id = static_cast<ImGuiID>(dockspaceId);
    ImGui::DockBuilderRemoveNode(id);
    ImGui::DockBuilderAddNode(id, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(id, ImVec2(width, height));

    // Flower-style large-viewport default (§7):
    // Left ~74% width for Scene View (+ collapsible Console below), right ~26% for tools.
    ImGuiID dockMain = id;
    ImGuiID dockRight =
        ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Right, 0.26F, nullptr, &dockMain);
    ImGuiID dockBottom =
        ImGui::DockBuilderSplitNode(dockMain, ImGuiDir_Down, 0.20F, nullptr, &dockMain);

    if (width >= 1800.F) {
        // Wide screen: inner column Hierarchy (top) + Inspector (bottom), outer column Render
        // Settings (with Renderer Info tabbed on demand); bottom split Content Browser | Console.
        ImGuiID dockRightOuter =
            ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Right, 0.45F, nullptr, &dockRight);
        ImGuiID dockRightBottom =
            ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Down, 0.62F, nullptr, &dockRight);
        ImGuiID dockBottomRight =
            ImGui::DockBuilderSplitNode(dockBottom, ImGuiDir_Right, 0.45F, nullptr, &dockBottom);
        ImGui::DockBuilderDockWindow("Hierarchy", dockRight);
        ImGui::DockBuilderDockWindow("Inspector", dockRightBottom);
        ImGui::DockBuilderDockWindow("Render Settings", dockRightOuter);
        ImGui::DockBuilderDockWindow("Renderer Info", dockRightOuter);
        ImGui::DockBuilderDockWindow("Content Browser", dockBottom);
        ImGui::DockBuilderDockWindow("Console", dockBottomRight);
    } else {
        // Compact / laptop screen: single right column (Hierarchy top, Inspector / Render Settings
        // / Renderer Info tabbed below) so 1280x720 retains >= 880 px viewport width.
        ImGuiID dockRightBottom =
            ImGui::DockBuilderSplitNode(dockRight, ImGuiDir_Down, 0.64F, nullptr, &dockRight);
        ImGui::DockBuilderDockWindow("Hierarchy", dockRight);
        ImGui::DockBuilderDockWindow("Inspector", dockRightBottom);
        ImGui::DockBuilderDockWindow("Render Settings", dockRightBottom);
        ImGui::DockBuilderDockWindow("Renderer Info", dockRightBottom);
        ImGui::DockBuilderDockWindow("Content Browser", dockBottom);
        ImGui::DockBuilderDockWindow("Console", dockBottom);
        if (!loadedIniFromDisk && width < 1400.F) {
            prefs.panels.console = false;
            prefs.panels.contentBrowser = false;
        }
    }

    ImGui::DockBuilderDockWindow("Scene View", dockMain);
    ImGui::DockBuilderFinish(id);
}

void EditorWorkbench::drawDockHostAndMenuBar(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    bool loadedIniFromDisk,
    bool& layoutInitialized,
    bool& resetLayoutRequested,
    bool& unsavedExitPopupRequested,
    bool& menuRequestedPureToggle) {
    const ImGuiViewport* mainVp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(mainVp->WorkPos);
    ImGui::SetNextWindowSize(mainVp->WorkSize);
    ImGui::SetNextWindowViewport(mainVp->ID);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.F);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.F, 0.F));
    constexpr ImGuiWindowFlags kHostFlags =
        ImGuiWindowFlags_MenuBar | ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
        ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus;
    ImGui::Begin("##AREngineDockHost", nullptr, kHostFlags);
    ImGui::PopStyleVar(3);

    if (ImGui::BeginMenuBar()) {
        if (ImGui::BeginMenu("File")) {
            const char* saveLabel = ctx.commands.isDirty() ? "Save Scene *" : "Save Scene";
            if (ImGui::MenuItem(saveLabel, "Ctrl+S")) {
                actions.requestSaveScene = true;
            }
            if (ImGui::MenuItem("Import Assets...")) {
                actions.requestImportAssetsDir = ctx.contentBrowser.currentDirectory();
            }
            ImGui::Separator();
            const std::filesystem::path presetPath =
                input.presetDirectory / std::filesystem::path(ctx.presetFilenameBuf.data());
            if (ImGui::MenuItem("Save Observation Preset")) {
                actions.requestSavePreset = presetPath;
            }
            if (ImGui::MenuItem("Load Observation Preset")) {
                actions.requestLoadPreset = presetPath;
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Exit")) {
                if (ctx.commands.isDirty() || ctx.commands.hasActivePreview()) {
                    unsavedExitPopupRequested = true;
                } else {
                    actions.requestExit = true;
                }
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Edit")) {
            if (ImGui::MenuItem("Undo", "Ctrl+Z", false, ctx.commands.canUndo())) {
                ctx.commands.requestUndo();
            }
            if (ImGui::MenuItem("Redo", "Ctrl+Y", false, ctx.commands.canRedo())) {
                ctx.commands.requestRedo();
            }
            ImGui::Separator();
            const bool hasSel = ctx.selection.valid();
            if (ImGui::MenuItem("Duplicate", "Ctrl+D", false, hasSel)) {
                actions.requestedDuplicateNode = ctx.selection.objectId;
            }
            if (ImGui::MenuItem("Delete", "Del", false, hasSel)) {
                actions.requestedDeleteNode = ctx.selection.objectId;
            }
            ImGui::Separator();
            const bool hasScene = input.outline != nullptr;
            if (ImGui::MenuItem("Create Point Light", nullptr, false, hasScene)) {
                EditorSpawnLightRequest req{};
                req.name = "Point Light";
                req.light.kind = scene::LocalLightKind::Point;
                req.light.color = {1.F, 0.96F, 0.88F};
                req.light.intensity = 30.F;
                req.light.range = 10.F;
                req.localTransform.position = {0.F, 2.0F, 0.F};
                actions.requestedSpawnLight = std::move(req);
            }
            if (ImGui::MenuItem("Create Spot Light", nullptr, false, hasScene)) {
                EditorSpawnLightRequest req{};
                req.name = "Spot Light";
                req.light.kind = scene::LocalLightKind::Spot;
                req.light.color = {1.F, 0.96F, 0.88F};
                req.light.intensity = 60.F;
                req.light.range = 12.F;
                req.light.innerConeRadians = 0.34906585F;
                req.light.outerConeRadians = 0.61086524F;
                req.localTransform.position = {0.F, 2.5F, 0.F};
                req.localTransform.rotation = {-0.5F, 0.F, 0.F, 0.8660254F};
                actions.requestedSpawnLight = std::move(req);
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("View")) {
            if (!input.sceneLibraryRoot.empty() && ImGui::BeginMenu("Demo Scenes")) {
                const bool busy = ctx.commands.isDirty() || ctx.commands.hasActivePreview();
                if (busy) {
                    ImGui::TextDisabled("Finish edits and save (Ctrl+S) before switching.");
                }
                for (const auto& entry : demoScenes) {
                    const auto scene = input.sceneLibraryRoot / entry.sceneRef;
                    std::error_code ec;
                    const bool ready =
                        std::filesystem::is_regular_file(scene, ec) &&
                        std::filesystem::is_directory(scene.parent_path() / "assets", ec);
                    if (ImGui::MenuItem(
                            entry.title,
                            ready ? nullptr : "Not installed",
                            input.sceneRef == entry.sceneRef,
                            ready && !busy)) {
                        actions.openScene = scene;
                    }
                }
                ImGui::EndMenu();
            }
            ImGui::MenuItem("Scene View", nullptr, &ctx.prefs.panels.sceneView);
            ImGui::MenuItem("Hierarchy", nullptr, &ctx.prefs.panels.hierarchy);
            ImGui::MenuItem("Inspector", nullptr, &ctx.prefs.panels.inspector);
            ImGui::MenuItem("Render Settings", nullptr, &ctx.prefs.panels.renderSettings);
            ImGui::MenuItem("Profiler Overlay", nullptr, &ctx.prefs.panels.profilerOverlay);
            ImGui::MenuItem("Renderer Info", nullptr, &ctx.prefs.panels.rendererInfo);
            ImGui::MenuItem("Content Browser", nullptr, &ctx.prefs.panels.contentBrowser);
            ImGui::MenuItem("Console", nullptr, &ctx.prefs.panels.console);
            ImGui::Separator();
            if (ImGui::MenuItem("Reset Layout")) {
                resetLayoutRequested = true;
                ctx.prefs.panels = EditorPanelVisibility{};
            }
            if (ImGui::MenuItem("Pure Viewport", "F11")) {
                menuRequestedPureToggle = true;
            }
            ImGui::EndMenu();
        }
        if (ImGui::BeginMenu("Render")) {
            static_cast<void>(drawViewModeMenuItems(ctx, input, actions));
            ImGui::Separator();
            if (ImGui::BeginMenu("Effects Settings")) {
                constexpr std::array<EffectPageId, 10> kMenuPages{
                    EffectPageId::SunAndSky,
                    EffectPageId::Shadows,
                    EffectPageId::AmbientOcclusion,
                    EffectPageId::Visibility,
                    EffectPageId::Transparency,
                    EffectPageId::AntiAliasing,
                    EffectPageId::Bloom,
                    EffectPageId::ColorAndExposure,
                    EffectPageId::Sharpen,
                    EffectPageId::ShaderLab,
                };
                for (const auto page : kMenuPages) {
                    if (ImGui::MenuItem(
                            effectPageTitle(page),
                            nullptr,
                            ctx.prefs.panels.renderSettings && ctx.renderNav.activePage == page)) {
                        ctx.renderNav.openPage(page, ctx.prefs.panels);
                    }
                }
                ImGui::EndMenu();
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Reload Shaders", "F5")) {
                actions.requestReloadShaders = true;
            }
            ImGui::EndMenu();
        }
        if (!ctx.prefs.panels.console) {
            std::size_t errorCount = 0u;
            for (const auto& entry : ctx.console.entries()) {
                if (entry.level == core::LogLevel::Error) {
                    ++errorCount;
                }
            }
            char consoleBtn[48]{};
            if (errorCount > 0u) {
                std::snprintf(consoleBtn, sizeof(consoleBtn), "Console (%zu err)", errorCount);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.68F, 0.20F, 0.20F, 0.90F));
            } else {
                std::snprintf(consoleBtn, sizeof(consoleBtn), "Console");
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.20F, 0.25F, 0.85F));
            }
            ImGui::SameLine(std::max(0.F, ImGui::GetWindowWidth() - 132.F));
            if (ImGui::SmallButton(consoleBtn)) {
                ctx.prefs.panels.console = true;
            }
            ImGui::PopStyleColor();
        }
        ImGui::EndMenuBar();
    }

    const ImGuiID dockspaceId = ImGui::GetID("AREngineDockSpace");
    if (!layoutInitialized || resetLayoutRequested) {
        if (!resetLayoutRequested && loadedIniFromDisk &&
            ImGui::DockBuilderGetNode(dockspaceId) != nullptr) {
            layoutInitialized = true;
        } else {
            buildDefaultDockLayout(
                dockspaceId, mainVp->WorkSize.x, mainVp->WorkSize.y, loadedIniFromDisk, ctx.prefs);
            layoutInitialized = true;
            resetLayoutRequested = false;
        }
    }
    ImGui::DockSpace(dockspaceId, ImVec2(0.F, 0.F), ImGuiDockNodeFlags_None);
    ImGui::End();
}

void EditorWorkbench::drawPanels(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    for (auto& panel : m_panels) {
        panel->onDraw(ctx, input, actions);
    }
}

void EditorWorkbench::drawUnsavedExitModal(
    bool& unsavedExitPopupRequested, EditorFrameActions& actions) const {
    if (unsavedExitPopupRequested) {
        ImGui::OpenPopup("Unsaved Scene Changes");
        unsavedExitPopupRequested = false;
    }
    if (ImGui::BeginPopupModal(
            "Unsaved Scene Changes", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextUnformatted("The current scene has unsaved modifications.");
        ImGui::TextUnformatted("Save changes before exiting AR Engine?");
        ImGui::Spacing();
        if (ImGui::Button("Save & Exit", ImVec2(110.F, 0.F))) {
            actions.requestSaveAndExit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.58F, 0.22F, 0.22F, 0.92F));
        if (ImGui::Button("Discard & Exit", ImVec2(110.F, 0.F))) {
            actions.requestExit = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(80.F, 0.F))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
}

} // namespace ar::app
