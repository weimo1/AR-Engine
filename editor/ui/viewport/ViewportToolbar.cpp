#include "editor/ui/viewport/ViewportToolbar.h"

#include "editor/ui/viewport/ViewModeCatalog.h"
#include "editor/ui/viewport/ViewModeController.h"
#include "editor/ui/viewport/ViewModeMenu.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {
namespace {

const char* effectStatusBadge(EffectPageId page, const EditorFrameInput& input) noexcept {
    switch (page) {
    case EffectPageId::SunAndSky:
        return input.activeSkySettings.renderSkybox ? "Sky" : "Off";
    case EffectPageId::Shadows:
        switch (input.activeShadowSettings.mode) {
        case render::DirectionalShadowMode::Off:
            return "Off";
        case render::DirectionalShadowMode::Single:
            return "Single";
        case render::DirectionalShadowMode::Csm:
            return "CSM";
        }
        return "Off";
    case EffectPageId::AmbientOcclusion:
        if (!input.activePostProcess.gtao.enabled) {
            return "Off";
        }
        return input.activePostProcess.gtao.temporalEnabled ? "Temporal" : "Spatial";
    case EffectPageId::Visibility:
        switch (input.activeHzbSettings.cullingMode) {
        case render::OcclusionCullingMode::FrustumOnly:
            return "Frustum";
        case render::OcclusionCullingMode::DepthPrepass:
            return "Prepass";
        case render::OcclusionCullingMode::HzbCurrentFrame:
            return "HZB";
        case render::OcclusionCullingMode::HzbTwoPass:
            return "TwoPass";
        }
        return "Frustum";
    case EffectPageId::Transparency:
        return input.activeTransparencyMode == render::TransparencyMode::WeightedBlendedOIT
                   ? "OIT"
                   : "Sorted";
    case EffectPageId::AntiAliasing:
        switch (input.activePostProcess.resolvedAntiAliasingMode()) {
        case render::AntiAliasingMode::Off:
            return "Off";
        case render::AntiAliasingMode::Fxaa:
            return "FXAA";
        case render::AntiAliasingMode::Taa:
            return "TAA";
        }
        return "Off";
    case EffectPageId::Bloom:
        return input.activePostProcess.bloom.enabled ? "On" : "Off";
    case EffectPageId::ColorAndExposure:
        switch (input.activePostProcess.toneMapping.mode) {
        case render::ToneMapMode::ACES:
            return "ACES";
        case render::ToneMapMode::AgX:
            return "AgX";
        case render::ToneMapMode::Reinhard:
            return "Reinhard";
        case render::ToneMapMode::Neutral:
            return "Neutral";
        }
        return "ACES";
    case EffectPageId::Sharpen:
        switch (input.activePostProcess.sharpen.mode) {
        case render::SharpenMode::Off:
            return "Off";
        case render::SharpenMode::UnsharpMask:
            return "Unsharp";
        case render::SharpenMode::Cas:
            return "CAS";
        case render::SharpenMode::Rcas:
            return "RCAS";
        }
        return "Off";
    case EffectPageId::ShaderLab:
        return input.activePostProcess.shaderLab.enabled ? "On" : "Off";
    case EffectPageId::Overview:
        return "";
    }
    return "";
}

void drawCameraPopupContents(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::TextDisabled(
        "Position: (%.2f, %.2f, %.2f)",
        input.activeCamera.position[0],
        input.activeCamera.position[1],
        input.activeCamera.position[2]);
    ImGui::TextDisabled("RMB + WASD / QE: Roam | F11: Pure Viewport");
    ImGui::Separator();
    if (ImGui::MenuItem("Reset Camera")) {
        actions.requestResetCamera = true;
    }
    ImGui::SeparatorText("Observation Preset");
    ImGui::SetNextItemWidth(200.F);
    ImGui::InputText(
        "##vp_preset_file", ctx.presetFilenameBuf.data(), ctx.presetFilenameBuf.size());
    const std::filesystem::path presetPath =
        input.presetDirectory / std::filesystem::path(ctx.presetFilenameBuf.data());
    if (ImGui::Button("Save Preset##vp_cam")) {
        actions.requestSavePreset = presetPath;
    }
    ImGui::SameLine();
    if (ImGui::Button("Load Preset##vp_cam")) {
        actions.requestLoadPreset = presetPath;
    }
}

void drawShowPopupContents(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::SeparatorText("Viewport Overlays");
    ImGui::MenuItem("Profiler HUD", nullptr, &ctx.prefs.panels.profilerOverlay);
    if (ctx.prefs.panels.profilerOverlay) {
        ImGui::MenuItem("Expanded Profiler", nullptr, &ctx.prefs.panels.profilerExpanded);
    }
    ImGui::MenuItem("Transform Gizmo", nullptr, &ctx.prefs.panels.showGizmo);

    ImGui::SeparatorText("Render Overlays (Modifies Output)");
    const bool csmActive = input.shadowsSupported && input.activeLight.castShadows &&
                           input.activeShadowSettings.mode == render::DirectionalShadowMode::Csm;
    bool tint = input.activeShadowSettings.visualizeCascades;
    if (ImGui::MenuItem("CSM Cascade Tint", nullptr, &tint, csmActive)) {
        auto& sh = ensureShadowEdit(input, actions);
        sh.visualizeCascades = tint;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            csmActive ? "Tints lit surfaces by CSM cascade index. Cleared on return to Lit."
                      : "Enable 4-Cascade CSM in Shadows settings.");
    }

    const auto freezes = inspectActiveFreezes(input);
    if (freezes.any()) {
        ImGui::SeparatorText("Active Diagnostic Freezes");
        if (ImGui::MenuItem("Unfreeze All Diagnostic Locks")) {
            clearAllFreezes(input, actions);
        }
    }
}

void drawEffectsPopupContents(EditorPanelContext& ctx, const EditorFrameInput& input) {
    const auto drawGroup = [&](const char* heading, std::initializer_list<EffectPageId> pages) {
        ImGui::SeparatorText(heading);
        for (const auto page : pages) {
            const bool selected =
                ctx.prefs.panels.renderSettings && ctx.renderNav.activePage == page;
            if (ImGui::MenuItem(effectPageTitle(page), effectStatusBadge(page, input), selected)) {
                ctx.renderNav.openPage(page, ctx.prefs.panels);
            }
        }
    };
    drawGroup(
        "Lighting",
        {EffectPageId::SunAndSky, EffectPageId::Shadows, EffectPageId::AmbientOcclusion});
    drawGroup("Visibility", {EffectPageId::Visibility, EffectPageId::Transparency});
    drawGroup(
        "Post Processing",
        {EffectPageId::AntiAliasing,
         EffectPageId::Bloom,
         EffectPageId::ColorAndExposure,
         EffectPageId::Sharpen});
    drawGroup("Experiments", {EffectPageId::ShaderLab});
}

void drawContextDebugBar(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    ViewModeId activeMode,
    const ActiveFreezeFlags& freezes,
    bool& interacted) {
    const ViewModeEntry& entry = findViewModeEntry(activeMode);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11F, 0.13F, 0.17F, 0.96F));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.F, 3.F));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(6.F, 2.F));
    const float barH = ImGui::GetFrameHeight() + 6.F;
    if (ImGui::BeginChild(
            "##SceneViewContextBar",
            ImVec2(0.F, barH),
            ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        interacted |= ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

        // Mode-specific contextual controls (only shown for the active diagnostic view).
        if (activeMode == ViewModeId::HzbFurthest || activeMode == ViewModeId::HzbClosest ||
            activeMode == ViewModeId::HzbOcclusionStatus ||
            activeMode == ViewModeId::HzbMipHeatmap) {
            const std::uint32_t vpW = input.viewport.width > 0u ? input.viewport.width : 1u;
            const std::uint32_t vpH = input.viewport.height > 0u ? input.viewport.height : 1u;
            const std::uint32_t mipCount = computeViewportHzbMipCount(vpW, vpH);
            const std::uint32_t maxMip = mipCount > 0u ? (mipCount - 1u) : 0u;
            if (activeMode == ViewModeId::HzbFurthest || activeMode == ViewModeId::HzbClosest) {
                int mip = static_cast<int>(
                    std::min<std::uint32_t>(input.activeHzbSettings.debugMipLevel, maxMip));
                ImGui::SetNextItemWidth(104.F);
                char fmtBuf[32]{};
                std::snprintf(fmtBuf, sizeof(fmtBuf), "Mip %%d / %u", maxMip);
                if (ImGui::SliderInt("##ctx_hzb_mip", &mip, 0, static_cast<int>(maxMip), fmtBuf)) {
                    auto& hzb = ensureHzbEdit(input, actions);
                    hzb.debugMipLevel = static_cast<std::uint32_t>(mip);
                }
                interacted |= ImGui::IsItemHovered() || ImGui::IsItemActive();
                const std::uint32_t mipW = std::max(1u, vpW >> static_cast<std::uint32_t>(mip));
                const std::uint32_t mipH = std::max(1u, vpH >> static_cast<std::uint32_t>(mip));
                ImGui::SameLine();
                ImGui::TextDisabled("%u x %u", mipW, mipH);
                ImGui::SameLine();
            }
        } else if (activeMode == ViewModeId::ShadowDepth) {
            const bool isCsm =
                input.activeShadowSettings.mode == render::DirectionalShadowMode::Csm;
            const std::uint32_t layers = isCsm ? input.activeShadowSettings.cascadeCount : 1u;
            if (isCsm && layers > 1u) {
                int layer1Based = static_cast<int>(std::min<std::uint32_t>(
                                      input.activeShadowSettings.debugLayer, layers - 1u)) +
                                  1;
                ImGui::SetNextItemWidth(108.F);
                char fmtBuf[32]{};
                std::snprintf(fmtBuf, sizeof(fmtBuf), "Layer %%d / %u", layers);
                if (ImGui::SliderInt(
                        "##ctx_shadow_layer", &layer1Based, 1, static_cast<int>(layers), fmtBuf)) {
                    auto& sh = ensureShadowEdit(input, actions);
                    sh.debugLayer = static_cast<std::uint32_t>(layer1Based - 1);
                }
                interacted |= ImGui::IsItemHovered() || ImGui::IsItemActive();
                ImGui::SameLine();
            } else {
                ImGui::TextDisabled("Layer 1 / 1");
                ImGui::SameLine();
            }
        } else if (entry.group == ViewModeGroup::AmbientOcclusion) {
            const auto quickAoBtn = [&](const char* lbl, ViewModeId id) {
                const auto avail = evaluateViewModeAvailability(id, input);
                const bool sel = (activeMode == id);
                if (!avail.available) {
                    ImGui::BeginDisabled();
                }
                if (sel) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.95F));
                }
                if (ImGui::SmallButton(lbl)) {
                    std::string err;
                    if (!applyViewModeSelection(id, input, actions, &err)) {
                        ctx.statusOk = false;
                        ctx.statusMessage = err;
                    }
                }
                if (sel) {
                    ImGui::PopStyleColor();
                }
                if (!avail.available) {
                    ImGui::EndDisabled();
                }
                interacted |= ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
                ImGui::SameLine();
            };
            quickAoBtn("Raw##ctx_ao", ViewModeId::GtaoRaw);
            quickAoBtn("Spatial##ctx_ao", ViewModeId::GtaoSpatial);
            quickAoBtn("Temporal##ctx_ao", ViewModeId::GtaoTemporal);
        }

        // Legend text if available and not Lit.
        if (activeMode != ViewModeId::Lit && entry.legend != nullptr && entry.legend[0] != '\0') {
            ImGui::TextDisabled("%s", entry.legend);
            ImGui::SameLine();
        }

        // Freeze warning badge (always visible while any diagnostic freeze is active).
        if (freezes.any()) {
            std::string frozenList;
            const auto addFrozen = [&](bool cond, const char* name) {
                if (!cond) {
                    return;
                }
                if (!frozenList.empty()) {
                    frozenList += ", ";
                }
                frozenList += name;
            };
            addFrozen(freezes.cullingCamera, "Cull Cam");
            addFrozen(freezes.hzbHistory, "HZB Hist");
            addFrozen(freezes.shadowFrustum, "Shadow Frustum");
            addFrozen(freezes.shadowAdaptiveRange, "Adaptive Range");
            addFrozen(freezes.cameraJitter, "Jitter");
            addFrozen(freezes.aoPhase, "AO Phase");
            ImGui::TextColored(ImVec4(0.98F, 0.74F, 0.28F, 1.0F), "FROZEN: %s", frozenList.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Unfreeze##ctx_unfreeze")) {
                clearAllFreezes(input, actions);
            }
            interacted |= ImGui::IsItemHovered();
            ImGui::SameLine();
        }

        // Right-aligned quick actions: [Lit] and [Settings]
        if (activeMode != ViewModeId::Lit || input.activeShadowSettings.visualizeCascades) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.52F, 0.34F, 0.92F));
            if (ImGui::SmallButton("Lit##ctx_return_lit")) {
                static_cast<void>(applyViewModeSelection(ViewModeId::Lit, input, actions));
            }
            ImGui::PopStyleColor();
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Return to Lit output and clear screen-replacing debug modes.");
                interacted = true;
            }
            ImGui::SameLine();
        }
        if (activeMode != ViewModeId::Lit && entry.relatedPage != EffectPageId::Overview) {
            if (ImGui::SmallButton("Settings##ctx_open_settings")) {
                ctx.renderNav.openPage(entry.relatedPage, ctx.prefs.panels);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Open %s settings", effectPageTitle(entry.relatedPage));
                interacted = true;
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor();
}

} // namespace

ViewportToolbarResult drawViewportToolbar(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::array<char, 64>& viewFilterBuf,
    float availableWidth) {
    ViewportToolbarResult result{};
    const ViewModeId activeMode = resolveActiveViewMode(input);
    const ViewModeEntry& activeEntry = findViewModeEntry(activeMode);
    const ActiveFreezeFlags freezes = inspectActiveFreezes(input);
    const bool compact = availableWidth < 560.F;

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.13F, 0.15F, 0.19F, 0.98F));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.F, 4.F));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5.F, 2.F));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 3.F);

    const float toolbarHeight = ImGui::GetFrameHeight() + 8.F;
    if (ImGui::BeginChild(
            "##SceneViewToolbar",
            ImVec2(0.F, toolbarHeight),
            ImGuiChildFlags_None,
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
        result.hoveredOrActive |=
            ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

        // 1. Camera (wide only; folded into More when compact)
        if (!compact) {
            if (ImGui::Button("Camera v##vp_cam_btn")) {
                ImGui::OpenPopup("##vp_cam_popup");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Camera controls, reset, and observation presets");
                result.hoveredOrActive = true;
            }
            if (ImGui::BeginPopup("##vp_cam_popup")) {
                result.hoveredOrActive = true;
                drawCameraPopupContents(ctx, input, actions);
                ImGui::EndPopup();
            }
            ImGui::SameLine();
        }

        // 2. Lit / View Mode selector (always visible)
        const bool isDebugActive =
            (activeMode != ViewModeId::Lit) || input.activeShadowSettings.visualizeCascades;
        if (isDebugActive) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.22F, 0.44F, 0.72F, 0.96F));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.28F, 0.52F, 0.82F, 1.0F));
        }
        char vmBtnLabel[96]{};
        if (activeMode == ViewModeId::Lit && input.activeShadowSettings.visualizeCascades) {
            std::snprintf(vmBtnLabel, sizeof(vmBtnLabel), "Lit + Cascades v##vp_vm_btn");
        } else {
            std::snprintf(
                vmBtnLabel, sizeof(vmBtnLabel), "%s v##vp_vm_btn", activeEntry.shortLabel);
        }
        if (ImGui::Button(vmBtnLabel)) {
            viewFilterBuf[0] = '\0';
            ImGui::OpenPopup("##vp_vm_popup");
        }
        if (isDebugActive) {
            ImGui::PopStyleColor(2);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(
                "Switch viewport visualization (GBuffer, Shadows, GTAO, HZB, Motion, TAA, "
                "Sharpen)");
            result.hoveredOrActive = true;
        }
        if (ImGui::BeginPopup("##vp_vm_popup")) {
            result.hoveredOrActive = true;
            if (drawViewModeMenuItems(ctx, input, actions, &viewFilterBuf)) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // 3. Show & Effects (wide only; folded into More when compact)
        if (!compact) {
            ImGui::SameLine();
            if (ImGui::Button("Show v##vp_show_btn")) {
                ImGui::OpenPopup("##vp_show_popup");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Toggle viewport overlays (Profiler HUD, Gizmo, Cascade Tint)");
                result.hoveredOrActive = true;
            }
            if (ImGui::BeginPopup("##vp_show_popup")) {
                result.hoveredOrActive = true;
                drawShowPopupContents(ctx, input, actions);
                ImGui::EndPopup();
            }

            ImGui::SameLine();
            if (ImGui::Button("Effects v##vp_fx_btn")) {
                ImGui::OpenPopup("##vp_fx_popup");
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Jump directly to an effect page in Render Settings");
                result.hoveredOrActive = true;
            }
            if (ImGui::BeginPopup("##vp_fx_popup")) {
                result.hoveredOrActive = true;
                drawEffectsPopupContents(ctx, input);
                ImGui::EndPopup();
            }
        }

        // 4. Right side: Transform tools (W / E / R) + More menu
        const float rightGroupW = compact ? 132.F : 202.F;
        const float targetRightX = availableWidth - rightGroupW;
        if (targetRightX > ImGui::GetCursorPosX() + 6.F) {
            ImGui::SameLine(targetRightX);
        } else {
            ImGui::SameLine();
        }

        const auto drawGizmoBtn =
            [&](const char* wideLbl, const char* compactLbl, const char* tip, GizmoMode mode) {
                const bool active = (ctx.gizmoMode == mode);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.95F));
                } else {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.20F, 0.25F, 0.90F));
                }
                if (ImGui::Button(compact ? compactLbl : wideLbl) && !ctx.activeGizmoDrag) {
                    ctx.gizmoMode = mode;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("%s", tip);
                    result.hoveredOrActive = true;
                }
                ImGui::PopStyleColor();
            };
        drawGizmoBtn("Move##vp_w", "W##vp_w", "Translate Gizmo (W)", GizmoMode::Translate);
        ImGui::SameLine(0.F, 3.F);
        drawGizmoBtn("Rotate##vp_e", "E##vp_e", "Rotate Gizmo (E)", GizmoMode::Rotate);
        ImGui::SameLine(0.F, 3.F);
        drawGizmoBtn("Scale##vp_r", "R##vp_r", "Scale Gizmo (R)", GizmoMode::Scale);
        ImGui::SameLine(0.F, 5.F);

        if (ImGui::Button("...##vp_more_btn")) {
            ImGui::OpenPopup("##vp_more_popup");
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("More viewport actions");
            result.hoveredOrActive = true;
        }
        if (ImGui::BeginPopup("##vp_more_popup")) {
            result.hoveredOrActive = true;
            if (compact) {
                if (ImGui::BeginMenu("Camera")) {
                    drawCameraPopupContents(ctx, input, actions);
                    ImGui::EndMenu();
                }
                if (ImGui::BeginMenu("Show")) {
                    drawShowPopupContents(ctx, input, actions);
                    ImGui::EndMenu();
                }
                if (ImGui::BeginMenu("Effects")) {
                    drawEffectsPopupContents(ctx, input);
                    ImGui::EndMenu();
                }
                ImGui::Separator();
            }
            if (ImGui::MenuItem("Reload Shaders", "F5")) {
                actions.requestReloadShaders = true;
            }
            ImGui::MenuItem("Renderer Info", nullptr, &ctx.prefs.panels.rendererInfo);
            ImGui::MenuItem("Render Settings", nullptr, &ctx.prefs.panels.renderSettings);
            ImGui::EndPopup();
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();

    // Conditional second strip: only shown when observing a non-Lit view or when freezes are
    // active.
    if (activeMode != ViewModeId::Lit || input.activeShadowSettings.visualizeCascades ||
        freezes.any()) {
        drawContextDebugBar(ctx, input, actions, activeMode, freezes, result.hoveredOrActive);
    }

    // Any open popup blocks underlying viewport clicks.
    if (ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        result.hoveredOrActive = true;
    }

    return result;
}

namespace {

struct ProfilerCardLayout {
    bool visible = false;
    ImVec2 cardMin{};
    ImVec2 cardMax{};
    struct NamedPassMs {
        std::string name;
        double ms = 0.0;
    };
    std::vector<NamedPassMs> topPasses;
};

[[nodiscard]] ProfilerCardLayout computeProfilerCardLayout(
    const EditorPanelContext& ctx,
    const EditorFrameInput& input,
    const ImVec2& imageMin,
    const ImVec2& imageSize) {
    ProfilerCardLayout layout{};
    if (!ctx.prefs.panels.profilerOverlay || imageSize.x < 220.F || imageSize.y < 72.F) {
        return layout;
    }
    const bool expanded = ctx.prefs.panels.profilerExpanded;
    const bool compactCard = imageSize.x < 520.F;
    const float cardW = expanded ? 276.F : (compactCard ? 224.F : 260.F);
    float cardH = compactCard ? 50.F : 44.F;

    if (expanded && input.frameProfile.available && !input.frameProfile.passes.empty()) {
        for (const auto& pass : input.frameProfile.passes) {
            if (pass.gpuMs.has_value() && std::isfinite(*pass.gpuMs)) {
                std::string label = pass.label;
                if (pass.occurrence > 0u) {
                    label += " #" + std::to_string(pass.occurrence);
                }
                layout.topPasses.push_back(
                    ProfilerCardLayout::NamedPassMs{std::move(label), *pass.gpuMs});
            }
        }
        std::ranges::sort(
            layout.topPasses, [](const auto& a, const auto& b) { return a.ms > b.ms; });
        if (layout.topPasses.size() > 3u) {
            layout.topPasses.resize(3u);
        }
    } else if (expanded && input.gpuTimings.available) {
        const auto pushIf = [&](const char* name, const std::optional<double>& value) {
            if (value.has_value() && std::isfinite(*value)) {
                layout.topPasses.push_back(ProfilerCardLayout::NamedPassMs{name, *value});
            }
        };
        pushIf("Shadow", input.gpuTimings.shadowMs);
        pushIf("Prepass", input.gpuTimings.depthPrepassMs);
        pushIf("HZB", input.gpuTimings.hzbBuildMs);
        pushIf("Cull", input.gpuTimings.cullMs);
        pushIf("GBuffer", input.gpuTimings.geometryMs);
        pushIf("Lighting", input.gpuTimings.lightingMs);
        pushIf("GTAO", input.gpuTimings.gtaoTotalMs);
        pushIf("TAA", input.gpuTimings.taaMs);
        pushIf("Bloom", input.gpuTimings.bloomMs);
        pushIf("Display", input.gpuTimings.displayMs);
        std::ranges::sort(
            layout.topPasses, [](const auto& a, const auto& b) { return a.ms > b.ms; });
        if (layout.topPasses.size() > 3u) {
            layout.topPasses.resize(3u);
        }
    }
    if (expanded) {
        cardH =
            114.F + static_cast<float>(std::max<std::size_t>(layout.topPasses.size(), 1u)) * 16.F;
    }
    layout.visible = true;
    layout.cardMin = ImVec2(imageMin.x + 10.F, imageMin.y + 10.F);
    layout.cardMax = ImVec2(layout.cardMin.x + cardW, layout.cardMin.y + cardH);
    return layout;
}

} // namespace

bool isPointInViewportProfilerOverlay(
    const EditorPanelContext& ctx,
    const EditorFrameInput& input,
    const ImVec2& imageMin,
    const ImVec2& imageSize,
    const ImVec2& point) noexcept {
    const auto layout = computeProfilerCardLayout(ctx, input, imageMin, imageSize);
    if (!layout.visible) {
        return false;
    }
    return point.x >= layout.cardMin.x && point.x <= layout.cardMax.x &&
           point.y >= layout.cardMin.y && point.y <= layout.cardMax.y;
}

bool drawViewportProfilerOverlay(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    const ImVec2& imageMin,
    const ImVec2& imageSize) {
    const auto layout = computeProfilerCardLayout(ctx, input, imageMin, imageSize);
    if (!layout.visible) {
        return false;
    }

    bool buttonHovered = false;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (dl == nullptr) {
        return false;
    }
    const bool expanded = ctx.prefs.panels.profilerExpanded;
    const auto& topPasses = layout.topPasses;
    const ImVec2 cardMin = layout.cardMin;
    const ImVec2 cardMax = layout.cardMax;
    const bool cardHovered = ImGui::IsMouseHoveringRect(cardMin, cardMax, false);
    dl->AddRectFilled(cardMin, cardMax, IM_COL32(14, 17, 22, 188), 5.F);
    dl->AddRect(cardMin, cardMax, IM_COL32(72, 84, 102, 160), 5.F);

    const double fps =
        ctx.smoothedFrameSeconds > 1e-5
            ? (1.0 / ctx.smoothedFrameSeconds)
            : (input.deltaSeconds > 1e-5F ? (1.0 / static_cast<double>(input.deltaSeconds)) : 0.0);
    char line1[128]{};
    std::snprintf(
        line1, sizeof(line1), "%.1f FPS | %ux%u", fps, input.viewport.width, input.viewport.height);
    char gpuBuf[48]{};
    if (input.gpuTimings.available && input.gpuTimings.totalGpuMs) {
        std::snprintf(gpuBuf, sizeof(gpuBuf), "%.2f ms", *input.gpuTimings.totalGpuMs);
    } else if (input.gpuTimings.available) {
        std::snprintf(gpuBuf, sizeof(gpuBuf), "waiting");
    } else {
        std::snprintf(gpuBuf, sizeof(gpuBuf), "n/a");
    }
    char line2[128]{};
    std::snprintf(line2, sizeof(line2), "CPU %.2f ms | GPU %s", input.appFrameMs, gpuBuf);

    dl->AddText(ImVec2(cardMin.x + 8.F, cardMin.y + 6.F), IM_COL32(235, 240, 248, 245), line1);
    dl->AddText(ImVec2(cardMin.x + 8.F, cardMin.y + 24.F), IM_COL32(182, 206, 232, 235), line2);

    ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 26.F, cardMin.y + 5.F));
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18F, 0.22F, 0.29F, 0.85F));
    if (ImGui::SmallButton(expanded ? "-##prof" : "+##prof")) {
        ctx.prefs.panels.profilerExpanded = !expanded;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(expanded ? "Collapse Profiler HUD" : "Expand Profiler HUD");
        buttonHovered = true;
    }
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
            ImVec2(cardMin.x + 8.F, cardMin.y + 44.F), IM_COL32(150, 168, 192, 220), frameLine);

        ImGui::SetCursorScreenPos(ImVec2(cardMax.x - 62.F, cardMin.y + 42.F));
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20F, 0.28F, 0.40F, 0.85F));
        if (ImGui::SmallButton("Details##prof")) {
            ctx.prefs.panels.rendererInfo = true;
            ImGui::SetWindowFocus("Renderer Info");
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Open Renderer Info performance panel");
            buttonHovered = true;
        }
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
            const std::size_t idx = (ctx.gpuHistoryOffset + i) % kEditorTimingHistoryLength;
            const float val = ctx.gpuHistory[idx];
            const float t =
                static_cast<float>(i) / static_cast<float>(kEditorTimingHistoryLength - 1u);
            const float normY = std::clamp(val / maxMs, 0.F, 1.F);
            const ImVec2 pt(graphMin.x + t * graphW, graphMax.y - normY * (graphH - 4.F) - 2.F);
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
                    passLine, sizeof(passLine), "%.2f ms  %s", pass.ms, pass.name.c_str());
                dl->AddText(ImVec2(cardMin.x + 8.F, passY), IM_COL32(212, 224, 240, 235), passLine);
                passY += 16.F;
            }
        }
    }
    return cardHovered || buttonHovered;
}

} // namespace ar::app
