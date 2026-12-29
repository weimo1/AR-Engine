#include "editor/ui/viewport/ViewModeMenu.h"

#include <algorithm>
#include <array>
#include <cctype>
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

bool matchesQuery(std::string_view text, std::string_view query) noexcept {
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

bool drawSingleViewModeItem(
    const ViewModeEntry& entry,
    ViewModeId activeMode,
    bool showGroupPrefix,
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions) {
    const auto avail = evaluateViewModeAvailability(entry.id, input);
    const bool selected = (activeMode == entry.id);

    std::string displayLabel;
    if (showGroupPrefix && entry.group != ViewModeGroup::Lit) {
        displayLabel = std::string(viewModeGroupLabel(entry.group)) + " / " + entry.label;
    } else {
        displayLabel = entry.label;
    }
    displayLabel += "##vm_";
    displayLabel += entry.stableId;

    const bool clicked = ImGui::MenuItem(displayLabel.c_str(), nullptr, selected, avail.available);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(320.F);
        if (!avail.available && !avail.reason.empty()) {
            ImGui::TextColored(
                ImVec4(0.98F, 0.62F, 0.36F, 1.0F), "Unavailable: %s", avail.reason.c_str());
        }
        if (entry.tooltip != nullptr && entry.tooltip[0] != '\0') {
            ImGui::TextUnformatted(entry.tooltip);
        }
        if (entry.legend != nullptr && entry.legend[0] != '\0') {
            ImGui::TextDisabled("Legend: %s", entry.legend);
        }
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
    if (clicked) {
        std::string reason;
        if (!applyViewModeSelection(entry.id, input, actions, &reason)) {
            ctx.statusOk = false;
            ctx.statusMessage = reason.empty() ? "View mode unavailable" : reason;
            return false;
        }
        return true;
    }
    return false;
}

} // namespace

bool drawViewModeMenuItems(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    std::array<char, 64>* filterBuf) {
    const ViewModeId activeMode = resolveActiveViewMode(input);
    const auto catalog = viewModeCatalog();
    bool changed = false;

    std::string_view query;
    if (filterBuf != nullptr) {
        ImGui::SetNextItemWidth(220.F);
        ImGui::InputTextWithHint(
            "##ViewModeFilter", "Filter view modes...", filterBuf->data(), filterBuf->size());
        query = std::string_view(filterBuf->data());
        ImGui::Separator();
    }

    if (!query.empty()) {
        int matchCount = 0;
        for (const auto& entry : catalog) {
            if (matchesQuery(entry.label, query) || matchesQuery(entry.stableId, query) ||
                matchesQuery(entry.shortLabel, query) ||
                matchesQuery(viewModeGroupLabel(entry.group), query)) {
                changed |= drawSingleViewModeItem(entry, activeMode, true, ctx, input, actions);
                ++matchCount;
            }
        }
        if (matchCount == 0) {
            ImGui::TextDisabled("No matching view modes");
        }
        return changed;
    }

    // Lit first (always one click away).
    changed |= drawSingleViewModeItem(
        findViewModeEntry(ViewModeId::Lit), activeMode, false, ctx, input, actions);
    ImGui::Separator();

    constexpr std::array<ViewModeGroup, 7> kGroups{
        ViewModeGroup::GBuffer,
        ViewModeGroup::Shadows,
        ViewModeGroup::AmbientOcclusion,
        ViewModeGroup::Visibility,
        ViewModeGroup::MotionVectors,
        ViewModeGroup::TemporalAA,
        ViewModeGroup::Sharpen,
    };

    for (const auto group : kGroups) {
        // Highlight submenu label if active view belongs to this group.
        const bool groupActive = (findViewModeEntry(activeMode).group == group);
        if (groupActive) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.48F, 0.80F, 1.0F, 1.0F));
        }
        const bool open = ImGui::BeginMenu(viewModeGroupLabel(group));
        if (groupActive) {
            ImGui::PopStyleColor();
        }
        if (open) {
            for (const auto& entry : catalog) {
                if (entry.group == group) {
                    changed |=
                        drawSingleViewModeItem(entry, activeMode, false, ctx, input, actions);
                }
            }
            if (group == ViewModeGroup::Shadows) {
                ImGui::Separator();
                const bool csmActive =
                    input.shadowsSupported && input.activeLight.castShadows &&
                    input.activeShadowSettings.mode == render::DirectionalShadowMode::Csm;
                bool tint = input.activeShadowSettings.visualizeCascades;
                if (ImGui::MenuItem("Cascade Tint Overlay", nullptr, &tint, csmActive)) {
                    auto& sh = ensureShadowEdit(input, actions);
                    sh.visualizeCascades = tint;
                    changed = true;
                }
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip(
                        csmActive ? "Tints lit pixels by active CSM cascade (0..3). Cleared when "
                                    "returning to Lit."
                                  : "Requires 4-Cascade CSM shadow mode.");
                }
            }
            ImGui::EndMenu();
        }
    }
    return changed;
}

} // namespace ar::app
