#include "editor/ui/panels/RenderSettingsPanel.h"

#include <cstdio>
#include <initializer_list>
#include <string>
#include <string_view>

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

std::string overviewStatusSummary(EffectPageId page, const EditorFrameInput& input) {
    switch (page) {
    case EffectPageId::SunAndSky:
        return input.activeSkySettings.renderSkybox ? "Sun + Sky" : "Sun Only";
    case EffectPageId::Shadows:
        switch (input.activeShadowSettings.mode) {
        case render::DirectionalShadowMode::Off:
            return "Off";
        case render::DirectionalShadowMode::Single:
            return "Single";
        case render::DirectionalShadowMode::Csm:
            return input.activeShadowSettings.usesAdaptiveRange() ? "CSM Adaptive" : "CSM 4x";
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
            return "Two Pass";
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
    case EffectPageId::ColorAndExposure: {
        constexpr const char* kTmNames[] = {"ACES", "AgX", "Reinhard", "Neutral"};
        const auto idx = static_cast<std::size_t>(input.activePostProcess.toneMapping.mode);
        char buf[48]{};
        std::snprintf(
            buf,
            sizeof(buf),
            "%s  %.1f EV",
            idx < 4u ? kTmNames[idx] : "ACES",
            input.activeExposureEV);
        return std::string(buf);
    }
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

void drawEffectOverviewList(
    EditorPanelContext& ctx, const EditorFrameInput& input, bool splitSidebar) {
    const auto drawCategory = [&](const char* heading, std::initializer_list<EffectPageId> pages) {
        ImGui::SeparatorText(heading);
        for (const auto page : pages) {
            const bool selected = (ctx.renderNav.activePage == page);
            const std::string status = overviewStatusSummary(page, input);
            const float availW = ImGui::GetContentRegionAvail().x;
            char rowId[96]{};
            std::snprintf(
                rowId, sizeof(rowId), "%s##nav_%s", effectPageTitle(page), effectPageKey(page));
            if (ImGui::Selectable(
                    rowId, selected, ImGuiSelectableFlags_None, ImVec2(availW, 0.F))) {
                ctx.renderNav.activePage = page;
            }
            if (!status.empty()) {
                const float badgeW = ImGui::CalcTextSize(status.c_str()).x;
                const float rightEdge = availW - badgeW - (splitSidebar ? 4.F : 16.F);
                if (rightEdge > ImGui::CalcTextSize(effectPageTitle(page)).x + 12.F) {
                    ImGui::SameLine(rightEdge);
                    ImGui::TextDisabled("%s", status.c_str());
                }
            }
            if (!splitSidebar) {
                ImGui::SameLine(std::max(0.F, availW - 10.F));
                ImGui::TextDisabled(">");
            }
        }
    };

    drawCategory(
        "Lighting",
        {EffectPageId::SunAndSky, EffectPageId::Shadows, EffectPageId::AmbientOcclusion});
    drawCategory("Visibility", {EffectPageId::Visibility, EffectPageId::Transparency});
    drawCategory(
        "Post Processing",
        {EffectPageId::AntiAliasing,
         EffectPageId::Bloom,
         EffectPageId::ColorAndExposure,
         EffectPageId::Sharpen});
    drawCategory("Experiments", {EffectPageId::ShaderLab});
}

void drawSearchResultsList(EditorPanelContext& ctx, std::string_view query) {
    ImGui::SeparatorText("Search Results");
    int count = 0;
    for (const auto& entry : settingsSearchCatalog()) {
        if (settingsQueryMatches(entry.title, query) ||
            settingsQueryMatches(entry.pathLabel, query) ||
            settingsQueryMatches(entry.keywords, query)) {
            const std::string id = std::string(entry.title) + "##srch_" + entry.pathLabel;
            if (ImGui::Selectable(id.c_str(), ctx.renderNav.activePage == entry.page)) {
                ctx.renderNav.activePage = entry.page;
                ctx.renderNav.searchBuf[0] = '\0';
            }
            ImGui::TextDisabled("  %s", entry.pathLabel);
            ++count;
        }
    }
    if (count == 0) {
        ImGui::TextDisabled("No matching effects or parameters.");
    }
}

void drawActiveDetailPage(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    LightingPageState& lightingState) {
    switch (ctx.renderNav.activePage) {
    case EffectPageId::Overview:
        break;
    case EffectPageId::SunAndSky:
        drawLightingSettingsPage(ctx, input, actions, lightingState);
        break;
    case EffectPageId::Shadows:
        drawShadowSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::AmbientOcclusion:
        drawGtaoSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::Visibility:
        drawVisibilitySettingsPage(ctx, input, actions);
        break;
    case EffectPageId::Transparency:
        drawTransparencySettingsPage(ctx, input, actions);
        break;
    case EffectPageId::AntiAliasing:
        drawAntiAliasingSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::Bloom:
        drawBloomSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::ColorAndExposure:
        drawColorExposureSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::Sharpen:
        drawSharpenSettingsPage(ctx, input, actions);
        break;
    case EffectPageId::ShaderLab:
        drawShaderLabSettingsPage(ctx, input, actions);
        break;
    }
}

} // namespace

void RenderSettingsPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    if (!ctx.prefs.panels.renderSettings) {
        m_lightingState.finalizeActiveLightDrag(ctx);
        return;
    }

    if (ctx.renderNav.focusRenderSettingsRequested) {
        ImGui::SetNextWindowFocus();
        ctx.renderNav.focusRenderSettingsRequested = false;
    }

    const bool open = ImGui::Begin("Render Settings", &ctx.prefs.panels.renderSettings);
    if (!open) {
        m_lightingState.finalizeActiveLightDrag(ctx);
        ImGui::End();
        return;
    }

    const auto finalizeIfLeftSunAndSky = [&](EffectPageId prevPage) {
        if (prevPage == EffectPageId::SunAndSky &&
            ctx.renderNav.activePage != EffectPageId::SunAndSky) {
            m_lightingState.finalizeActiveLightDrag(ctx);
        }
    };

    // Commit any active directional-light drag preview cleanly when navigating away from Sun & Sky
    // via external jump (Effects menu, Renderer Info, toolbar [Settings], etc.).
    finalizeIfLeftSunAndSky(m_lastDrawnPage);

    // Top search bar (always accessible from Overview or any detail page).
    ImGui::SetNextItemWidth(-1.F);
    if (ctx.renderNav.focusSearchRequested) {
        ImGui::SetKeyboardFocusHere();
        ctx.renderNav.focusSearchRequested = false;
    }
    ImGui::InputTextWithHint(
        "##RenderSettingsSearch",
        "Search effects & params (HZB, CSM, AO, Bias, History)...",
        ctx.renderNav.searchBuf.data(),
        ctx.renderNav.searchBuf.size());

    const std::string_view searchQuery(ctx.renderNav.searchBuf.data());
    const float panelW = ImGui::GetContentRegionAvail().x;
    const bool splitLayout = (panelW >= 540.F) && searchQuery.empty();

    // Reserve fixed footer height for Save Render Config & status line.
    const bool hasConfigBanner = input.renderConfig && (input.renderConfig->userIniCorrupted ||
                                                        input.renderConfig->hasUnsavedChanges);
    const bool hasStatusMsg = !ctx.statusMessage.empty();
    const float footerH = ImGui::GetFrameHeightWithSpacing() + 10.F +
                          (hasConfigBanner ? ImGui::GetTextLineHeightWithSpacing() : 0.F) +
                          (hasStatusMsg ? ImGui::GetTextLineHeightWithSpacing() : 0.F);
    const float bodyH = std::max(80.F, ImGui::GetContentRegionAvail().y - footerH);

    if (ImGui::BeginChild("##RenderSettingsBody", ImVec2(0.F, bodyH), ImGuiChildFlags_None)) {
        const EffectPageId pageBeforeBody = ctx.renderNav.activePage;
        if (!searchQuery.empty()) {
            // Entering search results hides the Sun & Sky sliders; finalize any active light drag.
            if (m_lastDrawnPage == EffectPageId::SunAndSky ||
                pageBeforeBody == EffectPageId::SunAndSky) {
                m_lightingState.finalizeActiveLightDrag(ctx);
            }
            drawSearchResultsList(ctx, searchQuery);
            finalizeIfLeftSunAndSky(pageBeforeBody);
        } else if (splitLayout) {
            if (ctx.renderNav.activePage == EffectPageId::Overview) {
                ctx.renderNav.activePage = EffectPageId::SunAndSky;
            }
            const float sidebarW = 188.F;
            if (ImGui::BeginChild(
                    "##RenderSettingsSidebar", ImVec2(sidebarW, 0.F), ImGuiChildFlags_Borders)) {
                drawEffectOverviewList(ctx, input, true);
            }
            ImGui::EndChild();
            finalizeIfLeftSunAndSky(pageBeforeBody);
            ImGui::SameLine();
            if (ImGui::BeginChild("##RenderSettingsDetailPane", ImVec2(0.F, 0.F))) {
                ImGui::TextDisabled("Effects / %s", effectPageTitle(ctx.renderNav.activePage));
                ImGui::Separator();
                drawActiveDetailPage(ctx, input, actions, m_lightingState);
            }
            ImGui::EndChild();
        } else if (ctx.renderNav.activePage == EffectPageId::Overview) {
            drawEffectOverviewList(ctx, input, false);
        } else {
            if (ImGui::SmallButton("< Effects##nav_back")) {
                m_lightingState.finalizeActiveLightDrag(ctx);
                ctx.renderNav.activePage = EffectPageId::Overview;
            }
            ImGui::SameLine();
            ImGui::Text("/  %s", effectPageTitle(ctx.renderNav.activePage));
            ImGui::Separator();
            drawActiveDetailPage(ctx, input, actions, m_lightingState);
        }
    }
    ImGui::EndChild();

    // Fixed footer action bar (always accessible regardless of active page or scroll position).
    ImGui::Separator();
    if (input.renderConfig && input.renderConfig->userIniCorrupted) {
        ImGui::TextColored(
            ImVec4(0.96F, 0.42F, 0.42F, 1.F), "user.ini corrupted; save disabled until repaired.");
    } else if (input.renderConfig && input.renderConfig->hasUnsavedChanges) {
        ImGui::TextColored(
            ImVec4(0.95F, 0.78F, 0.28F, 1.F),
            "Unsaved render config changes (session-only until saved).");
    }

    const bool saveDisabled = input.renderConfig && input.renderConfig->userIniCorrupted;
    if (saveDisabled) {
        ImGui::BeginDisabled();
    }
    if (ImGui::Button("Save Render Config")) {
        actions.requestSaveRenderConfig = true;
    }
    if (saveDisabled) {
        ImGui::EndDisabled();
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip(
            "Persists managed render settings to user.ini.\n"
            "Does not save scene edits (Ctrl+S) or temporary debug views.");
    }

    ImGui::SameLine();
    if (ImGui::Button("More...##rs_more")) {
        ImGui::OpenPopup("##rs_more_popup");
    }
    if (ImGui::BeginPopup("##rs_more_popup")) {
        if (ImGui::MenuItem("Export default.ini (Factory Reference)")) {
            actions.requestExportDefaultConfig = true;
        }
        if (ImGui::MenuItem("Open Renderer Info")) {
            ctx.prefs.panels.rendererInfo = true;
            ImGui::SetWindowFocus("Renderer Info");
        }
        ImGui::EndPopup();
    }

    if (hasStatusMsg) {
        const ImVec4 color =
            ctx.statusOk ? ImVec4(0.45F, 0.92F, 0.55F, 1.F) : ImVec4(0.96F, 0.42F, 0.42F, 1.F);
        ImGui::TextColored(color, "%s", ctx.statusMessage.c_str());
    }

    m_lastDrawnPage = searchQuery.empty() ? ctx.renderNav.activePage : EffectPageId::Overview;
    ImGui::End();
}

} // namespace ar::app
