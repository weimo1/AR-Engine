#include "editor/ui/settings/SettingsCommon.h"

#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <string>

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

constexpr std::array<SettingsSearchEntry, 32> kSearchCatalog = {{
    // Lighting
    {EffectPageId::SunAndSky,
     "Sun & Sky",
     "Lighting / Sun & Sky",
     "sun sky hdr skybox ibl environment directional light azimuth elevation intensity color"},
    {EffectPageId::SunAndSky,
     "Directional Light",
     "Lighting / Sun & Sky / Directional Light",
     "sun light direction intensity color cast shadows azimuth elevation"},
    {EffectPageId::SunAndSky,
     "HDR Skybox & Environment",
     "Lighting / Sun & Sky / Environment",
     "hdr skybox rotation intensity neutral environment bake"},

    {EffectPageId::Shadows,
     "Shadows (CSM)",
     "Lighting / Shadows",
     "shadow csm cascade directional map resolution distance lambda blend fade pcf"},
    {EffectPageId::Shadows,
     "Depth Bias (Shadows)",
     "Lighting / Shadows / Depth Bias",
     "shadow depth bias acne peter panning csm"},
    {EffectPageId::Shadows,
     "Normal Bias (Shadows)",
     "Lighting / Shadows / Normal Bias",
     "shadow normal bias texels csm single"},
    {EffectPageId::Shadows,
     "Shadow Frustum Freeze & Cascades",
     "Lighting / Shadows / Diagnostics",
     "freeze frustum cascade tint visualize layer depth"},

    {EffectPageId::AmbientOcclusion,
     "Ambient Occlusion (GTAO)",
     "Lighting / Ambient Occlusion",
     "ao gtao screen space occlusion radius strength falloff samples"},
    {EffectPageId::AmbientOcclusion,
     "GTAO Depth Prefilter & Backends",
     "Lighting / Ambient Occlusion / Advanced",
     "gtao depth mips prefilter raster compute blur shared lod"},
    {EffectPageId::AmbientOcclusion,
     "GTAO Thin Occluder & Radius Cap",
     "Lighting / Ambient Occlusion / Advanced",
     "thin occluder thickness flower xegtao radius cap"},
    {EffectPageId::AmbientOcclusion,
     "Temporal GTAO & History",
     "Lighting / Ambient Occlusion / Temporal",
     "temporal gtao ao history phase variance gamma adaptive weight reject"},

    // Visibility
    {EffectPageId::Visibility,
     "Occlusion Culling & HZB",
     "Visibility / Occlusion Culling & HZB",
     "hzb occlusion culling frustum prepass current frame two pass visibility"},
    {EffectPageId::Visibility,
     "Depth Bias (HZB)",
     "Visibility / Occlusion Culling & HZB / Depth Bias",
     "hzb depth bias guard pixels conservative occlusion"},
    {EffectPageId::Visibility,
     "Closest HZB & Freeze Diagnostics",
     "Visibility / Occlusion Culling & HZB / Diagnostics",
     "hzb closest mip heatmap status freeze culling camera history"},

    {EffectPageId::Transparency,
     "Transparency",
     "Visibility / Transparency",
     "transparent sorted alpha weighted blended oit glass"},

    // Post Processing
    {EffectPageId::AntiAliasing,
     "Anti-Aliasing (Off / FXAA / TAA)",
     "Post Processing / Anti-Aliasing",
     "aa anti aliasing fxaa taa native temporal"},
    {EffectPageId::AntiAliasing,
     "TAA History, Clipping & Disocclusion",
     "Post Processing / Anti-Aliasing / TAA",
     "taa history weight variance clip ycocg aabb velocity dilation catmull rom karis reactive "
     "sky"},
    {EffectPageId::AntiAliasing,
     "Camera Jitter & Motion Diagnostics",
     "Post Processing / Anti-Aliasing / Diagnostics",
     "jitter halton phase motion vector direction magnitude invalid"},
    {EffectPageId::AntiAliasing,
     "FXAA Quality",
     "Post Processing / Anti-Aliasing / FXAA",
     "fxaa contrast threshold relative subpixel"},

    {EffectPageId::Bloom,
     "Bloom",
     "Post Processing / Bloom",
     "bloom hdr threshold intensity knee mip glow"},
    {EffectPageId::ColorAndExposure,
     "Color & Exposure",
     "Post Processing / Color & Exposure",
     "exposure ev tone mapping aces agx reinhard neutral"},
    {EffectPageId::ColorAndExposure,
     "Tone Mapping Curve",
     "Post Processing / Color & Exposure / Tone Mapping",
     "tonemap aces agx reinhard khronos pbr neutral"},
    {EffectPageId::ColorAndExposure,
     "Exposure (EV)",
     "Post Processing / Color & Exposure / Exposure",
     "exposure ev brightness reset"},

    {EffectPageId::Sharpen,
     "Adaptive Sharpen",
     "Post Processing / Sharpen",
     "sharpen cas rcas unsharp mask contrast strength"},
    {EffectPageId::ShaderLab,
     "Shader Lab",
     "Experiments / Shader Lab",
     "shader lab experiment params p0 p1 p2 p3"},
}};

const char* shortSourceTag(ConfigValueSource src) noexcept {
    switch (src) {
    case ConfigValueSource::FactoryDefault:
        return "Def";
    case ConfigValueSource::SceneBaseline:
        return "Scene";
    case ConfigValueSource::ProjectIni:
        return "Proj";
    case ConfigValueSource::UserIni:
        return "User";
    case ConfigValueSource::SessionEdit:
        return "Edit*";
    }
    return "Def";
}

} // namespace

void LightingPageState::finalizeActiveLightDrag(EditorPanelContext& ctx) noexcept {
    const bool hasLightPreview =
        ctx.commands.hasActivePreview() &&
        (hasDragInitialLight || ctx.commands.activePreviewKey().starts_with("dir_light_"));
    if (hasLightPreview) {
        ctx.commands.requestCommitPreview();
    }
    hasDragInitialLight = false;
    dragInitialLightOverride.reset();
    activeLightPreviewKey.clear();
}

std::span<const SettingsSearchEntry> settingsSearchCatalog() noexcept {
    // Only return populated entries (kSearchCatalog has 25 active entries).
    std::size_t count = 0u;
    for (const auto& entry : kSearchCatalog) {
        if (entry.title != nullptr && entry.title[0] != '\0') {
            ++count;
        }
    }
    return std::span<const SettingsSearchEntry>(kSearchCatalog.data(), count);
}

bool settingsQueryMatches(std::string_view text, std::string_view query) noexcept {
    if (query.empty()) {
        return true;
    }
    if (query.size() > text.size()) {
        return false;
    }
    for (std::size_t i = 0u; i + query.size() <= text.size(); ++i) {
        bool ok = true;
        for (std::size_t j = 0u; j < query.size(); ++j) {
            if (std::tolower(static_cast<unsigned char>(text[i + j])) !=
                std::tolower(static_cast<unsigned char>(query[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            return true;
        }
    }
    return false;
}

void drawConfigKeyContext(
    std::string_view key, const EditorFrameInput& input, EditorFrameActions& actions) {
    const auto* ksnap = input.renderConfig ? input.renderConfig->findKey(key) : nullptr;
    if (ksnap == nullptr) {
        return;
    }
    const std::string popupId = "##cfg_ctx_" + ksnap->key;
    const bool modified = ksnap->hasUserOverride || ksnap->hasSessionChange;

    // Right-clicking the preceding control opens the same source/reset menu.
    if (ImGui::BeginPopupContextItem(popupId.c_str())) {
        ImGui::TextDisabled("%s", ksnap->key.c_str());
        ImGui::Text("Source: %s", configValueSourceLabel(ksnap->source));
        ImGui::Separator();
        if (ImGui::MenuItem("Reset to Inherited", nullptr, false, modified)) {
            actions.requestResetRenderKeyToInherited = ksnap->key;
        }
        if (ImGui::MenuItem("Reset to Factory")) {
            actions.requestResetRenderKeyToFactory = ksnap->key;
        }
        ImGui::EndPopup();
    }

    ImGui::SameLine();
    if (ksnap->hasSessionChange) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.46F, 0.36F, 0.14F, 0.85F));
    } else if (ksnap->hasUserOverride) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.20F, 0.34F, 0.50F, 0.80F));
    } else {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.16F, 0.18F, 0.22F, 0.70F));
    }
    const std::string badgeLabel =
        std::string(shortSourceTag(ksnap->source)) + "##badge_" + ksnap->key;
    if (ImGui::SmallButton(badgeLabel.c_str())) {
        ImGui::OpenPopup(popupId.c_str());
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(
            "%s\nSource: %s\nClick or right-click control to Inherit or Reset to Factory.",
            ksnap->key.c_str(),
            configValueSourceLabel(ksnap->source));
    }
    ImGui::PopStyleColor();
}

void drawVisualizationStrip(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::initializer_list<ViewModeId> modes,
    const char* stripId) {
    ImGui::PushID(stripId != nullptr ? stripId : "primary");
    EditorFrameInput effectiveInput = input;
    if (actions.requestedViewMode.has_value()) {
        effectiveInput.activeViewMode = *actions.requestedViewMode;
    }
    if (actions.requestedPostProcess.has_value()) {
        effectiveInput.activePostProcess = *actions.requestedPostProcess;
    }
    if (actions.requestedShadowSettings.has_value()) {
        effectiveInput.activeShadowSettings = *actions.requestedShadowSettings;
    }
    if (actions.requestedHzbSettings.has_value()) {
        effectiveInput.activeHzbSettings = *actions.requestedHzbSettings;
    }
    if (actions.requestedLight.has_value()) {
        effectiveInput.activeLight = *actions.requestedLight;
    }
    const ViewModeId activeMode = resolveActiveViewMode(effectiveInput);
    ImGui::SeparatorText("Visualization");
    bool first = true;
    float rowCursorX = 0.F;
    const float maxX = ImGui::GetContentRegionAvail().x;
    for (const auto modeId : modes) {
        const auto& entry = findViewModeEntry(modeId);
        const auto avail = evaluateViewModeAvailability(modeId, effectiveInput);
        const bool selected = (activeMode == modeId);

        const float approxW =
            static_cast<float>(std::char_traits<char>::length(entry.label)) * 7.2F + 18.F;
        if (!first && (rowCursorX + approxW) < maxX) {
            ImGui::SameLine(0.F, 4.F);
        } else if (!first) {
            rowCursorX = 0.F;
        }
        first = false;

        if (!avail.available) {
            ImGui::BeginDisabled();
        }
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.48F, 0.78F, 0.95F));
        }
        const std::string btnId = std::string(entry.label) + "##vis_" + entry.stableId;
        if (ImGui::SmallButton(btnId.c_str())) {
            std::string reason;
            if (!applyViewModeSelection(modeId, input, actions, &reason)) {
                ctx.statusOk = false;
                ctx.statusMessage = reason;
            }
        }
        if (selected) {
            ImGui::PopStyleColor();
        }
        if (!avail.available) {
            ImGui::EndDisabled();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            if (!avail.available && !avail.reason.empty()) {
                ImGui::SetTooltip("Unavailable: %s", avail.reason.c_str());
            } else if (entry.tooltip != nullptr && entry.tooltip[0] != '\0') {
                ImGui::SetTooltip("%s", entry.tooltip);
            }
        }
        rowCursorX += ImGui::GetItemRectSize().x + 4.F;
    }

    if (activeMode != ViewModeId::Lit) {
        if ((rowCursorX + 52.F) < maxX) {
            ImGui::SameLine(0.F, 6.F);
        }
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.24F, 0.52F, 0.34F, 0.92F));
        if (ImGui::SmallButton("Lit##vis_return_lit")) {
            static_cast<void>(applyViewModeSelection(ViewModeId::Lit, input, actions));
        }
        ImGui::PopStyleColor();
    }
    ImGui::PopID();
}

std::string formatOptionalGpuMs(
    const std::optional<double>& value, bool gpuAvailable, const char* inactiveLabel) {
    if (value.has_value() && std::isfinite(*value)) {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "%.3f ms", *value);
        return std::string(buf);
    }
    if (!gpuAvailable) {
        return "n/a";
    }
    return inactiveLabel != nullptr ? std::string(inactiveLabel) : std::string("waiting");
}

void drawPipelineStageRow(
    const char* stageName,
    bool active,
    const std::optional<double>& gpuMs,
    bool gpuAvailable,
    const char* disabledReason) {
    if (!active) {
        ImGui::TextDisabled("  %-22s  [%s]", stageName, disabledReason);
        return;
    }
    const std::string timing = formatOptionalGpuMs(gpuMs, gpuAvailable, "waiting");
    ImGui::Text("  %-22s  %s", stageName, timing.c_str());
}

} // namespace ar::app
