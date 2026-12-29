#include "editor/ui/settings/SettingsCommon.h"

#include <array>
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

std::string formatSdsmStatusFlags(std::uint32_t flags) {
    if (flags == 0u) {
        return "Steady";
    }
    std::string out;
    const auto add = [&](bool cond, const char* tag) {
        if (!cond) {
            return;
        }
        if (!out.empty()) {
            out += " | ";
        }
        out += tag;
    };
    add((flags & render::sdsm_status::kFallbackToFixed) != 0u, "Fallback(Fixed)");
    add((flags & render::sdsm_status::kFrozen) != 0u, "Frozen");
    add((flags & render::sdsm_status::kUsedTransparentBounds) != 0u, "+Transparent");
    add((flags & render::sdsm_status::kExpanded) != 0u, "Expanded");
    add((flags & render::sdsm_status::kHeldByHysteresis) != 0u, "Hysteresis Hold");
    add((flags & render::sdsm_status::kShrunk) != 0u, "Shrinking");
    return out.empty() ? "Steady" : out;
}

} // namespace

void drawShadowSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_shadows");

    const auto cur = [&]() -> const render::DirectionalShadowSettings& {
        return currentShadowSettings(input, actions);
    };
    const auto edit = [&]() -> render::DirectionalShadowSettings& {
        return ensureShadowEdit(input, actions);
    };

    if (!input.shadowsSupported) {
        ImGui::TextColored(
            ImVec4(0.96F, 0.72F, 0.35F, 1.0F), "Directional shadows were disabled at startup.");
    } else if (!input.activeLight.castShadows) {
        ImGui::TextColored(
            ImVec4(0.96F, 0.72F, 0.35F, 1.0F),
            "Sun light shadow casting is disabled in Sun & Sky.");
    }

    constexpr std::array<const char*, render::kDirectionalShadowModeCount> kShadowModes{
        "Off", "Single (1 Layer)", "4-Cascade CSM"};
    int shModeIdx = static_cast<int>(cur().mode);
    if (ImGui::Combo(
            "Shadow Mode",
            &shModeIdx,
            kShadowModes.data(),
            static_cast<int>(kShadowModes.size()))) {
        edit().mode = static_cast<render::DirectionalShadowMode>(shModeIdx);
    }
    drawConfigKeyContext("r.shadow.mode", input, actions);

    const bool enabled = (cur().mode != render::DirectionalShadowMode::Off);
    const bool isCsm = (cur().mode == render::DirectionalShadowMode::Csm);

    if (enabled) {
        if (isCsm) {
            constexpr std::array<const char*, render::kShadowSplitModeCount> kSplitModes{
                "Fixed Practical Split (Default)", "Adaptive Range (Min/Max SDSM)"};
            int splitIdx = static_cast<int>(cur().splitMode);
            if (ImGui::Combo(
                    "Split Mode",
                    &splitIdx,
                    kSplitModes.data(),
                    static_cast<int>(kSplitModes.size()))) {
                edit().splitMode = static_cast<render::ShadowSplitMode>(splitIdx);
            }
            drawConfigKeyContext("r.shadow.splitMode", input, actions);
        }

        constexpr std::array<std::uint32_t, 4u> kResOptions{512u, 1024u, 2048u, 4096u};
        constexpr std::array<const char*, 4u> kResLabels{
            "512 x 512", "1024 x 1024", "2048 x 2048", "4096 x 4096"};
        int resIdx = 2;
        for (int i = 0; i < 4; ++i) {
            if (kResOptions[static_cast<std::size_t>(i)] == cur().resolution) {
                resIdx = i;
                break;
            }
        }
        if (ImGui::Combo(
                "Resolution", &resIdx, kResLabels.data(), static_cast<int>(kResLabels.size()))) {
            edit().resolution = kResOptions[static_cast<std::size_t>(resIdx)];
        }
        drawConfigKeyContext("r.shadow.resolution", input, actions);

        if (isCsm) {
            float maxDist = cur().maxDistance;
            if (ImGui::SliderFloat("Max Distance (m)", &maxDist, 10.0F, 500.0F, "%.1f m")) {
                edit().maxDistance = maxDist;
            }
            drawConfigKeyContext("r.shadow.distance", input, actions);

            float lambda = cur().splitLambda;
            if (ImGui::SliderFloat("Split Lambda", &lambda, 0.0F, 1.0F, "%.2f")) {
                edit().splitLambda = lambda;
            }
            drawConfigKeyContext("r.shadow.splitLambda", input, actions);
        }

        float pcf = cur().pcfRadiusTexels;
        if (ImGui::SliderFloat("PCF Radius (texels)", &pcf, 0.0F, 4.0F, "%.2f")) {
            edit().pcfRadiusTexels = pcf;
        }
        drawConfigKeyContext("r.shadow.pcfRadius", input, actions);
    }

    if (cur().usesAdaptiveRange()) {
        ImGui::SeparatorText("Adaptive Range (Min/Max SDSM)");
        float padding = cur().adaptiveRangePadding;
        if (ImGui::SliderFloat("Range Padding", &padding, 0.0F, 0.30F, "%.3f")) {
            edit().adaptiveRangePadding = padding;
        }
        drawConfigKeyContext("r.shadow.adaptivePadding", input, actions);

        float shrinkRate = cur().adaptiveShrinkRate;
        if (ImGui::SliderFloat("Max Shrink Rate", &shrinkRate, 0.01F, 1.0F, "%.2f /frame")) {
            edit().adaptiveShrinkRate = shrinkRate;
        }
        drawConfigKeyContext("r.shadow.adaptiveShrinkRate", input, actions);

        int hyst = static_cast<int>(cur().adaptiveHysteresisFrames);
        if (ImGui::SliderInt("Shrink Hysteresis (frames)", &hyst, 0, 60)) {
            edit().adaptiveHysteresisFrames = static_cast<std::uint32_t>(hyst);
        }
        drawConfigKeyContext("r.shadow.adaptiveHysteresis", input, actions);

        if (input.gpuTimings.sdsmStats.has_value()) {
            const auto& st = *input.gpuTimings.sdsmStats;
            const std::string statusText = formatSdsmStatusFlags(st.statusFlags);
            ImGui::Text(
                "Effective Depth: [%.2f m, %.2f m]  (Raw: [%.2f, %.2f] m)",
                st.effectiveNear,
                st.effectiveFar,
                st.rawNear,
                st.rawFar);
            ImGui::TextDisabled(
                "Valid Pixels: %u | Hold: %u f | State: %s",
                st.validPixelCount,
                st.holdFramesRemaining,
                statusText.c_str());
            const std::uint32_t cc = st.cascadeCount > 0u && st.cascadeCount <= 4u
                                         ? st.cascadeCount
                                         : cur().cascadeCount;
            ImGui::TextDisabled("Cascade Split Comparison (Fixed vs Adaptive):");
            for (std::uint32_t ci = 0u; ci < cc; ++ci) {
                const float fixTex = st.fixedWorldTexelSize[ci];
                const float adpTex = st.worldTexelSize[ci];
                const float ratio = (adpTex > 1e-6F && fixTex > 1e-6F) ? (fixTex / adpTex) : 1.0F;
                ImGui::TextDisabled(
                    "  C%u: Fixed %.1fm (%.3fm/tx) -> Adapt %.1fm (%.3fm/tx, %.2fx)",
                    ci + 1u,
                    st.fixedSplitFar[ci],
                    fixTex,
                    st.splitFar[ci],
                    adpTex,
                    ratio);
            }
        } else {
            ImGui::TextDisabled("Adaptive range stats: waiting for completed async GPU frame");
        }
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    const bool curEnabled = (cur().mode != render::DirectionalShadowMode::Off);
    const bool curIsCsm = (cur().mode == render::DirectionalShadowMode::Csm);
    const bool curIsAdaptive = cur().usesAdaptiveRange();
    const std::uint32_t layers = curIsCsm ? cur().cascadeCount : (curEnabled ? 1u : 0u);
    const double shadowVramMiB = static_cast<double>(cur().resolution) *
                                 static_cast<double>(cur().resolution) * 4.0 *
                                 static_cast<double>(layers) / (1024.0 * 1024.0);
    if (curEnabled) {
        ImGui::TextDisabled(
            "Shadow Map VRAM: %.2f MiB (%ux%u x %u D32F)",
            shadowVramMiB,
            cur().resolution,
            cur().resolution,
            layers);
    } else {
        ImGui::TextDisabled("Shadow Map VRAM: 0.00 MiB (pruned)");
    }
    if (curIsAdaptive && input.activeLight.castShadows) {
        drawPipelineStageRow(
            "Scene Depth Range",
            true,
            input.gpuTimings.sdsmDepthRangeMs,
            input.gpuTimings.available,
            "waiting");
        drawPipelineStageRow(
            "Cascade Prepare",
            true,
            input.gpuTimings.sdsmCascadePrepareMs,
            input.gpuTimings.available,
            "waiting");
    }
    drawPipelineStageRow(
        "Shadow Map Total",
        curEnabled && input.activeLight.castShadows,
        input.gpuTimings.shadowMs,
        input.gpuTimings.available,
        "off");
    if (curIsCsm && input.activeLight.castShadows) {
        for (std::uint32_t ci = 0u; ci < 4u; ++ci) {
            const auto& cCull = input.gpuTimings.shadowCascadeCullMs[ci];
            const auto& cDraw = input.gpuTimings.shadowCascadeDrawMs[ci];
            if (cCull || cDraw) {
                const std::string cullStr =
                    formatOptionalGpuMs(cCull, input.gpuTimings.available, "waiting");
                const std::string drawStr =
                    formatOptionalGpuMs(cDraw, input.gpuTimings.available, "waiting");
                ImGui::TextDisabled(
                    "    Cascade %u: cull %s | draw %s", ci + 1u, cullStr.c_str(), drawStr.c_str());
            }
        }
    }

    if (curIsAdaptive) {
        drawVisualizationStrip(
            ctx,
            input,
            actions,
            {ViewModeId::ShadowDepth,
             ViewModeId::SdsmValidDepthRange,
             ViewModeId::SdsmCascadeCoverage,
             ViewModeId::SdsmSplitDistribution,
             ViewModeId::SdsmTexelDensity,
             ViewModeId::SdsmFixedVsAdaptive},
            "shadow_adaptive_vis");
    } else {
        drawVisualizationStrip(ctx, input, actions, {ViewModeId::ShadowDepth}, "shadow_fixed_vis");
    }
    if (curIsCsm) {
        ImGui::SameLine();
        bool tint = cur().visualizeCascades;
        if (ImGui::Checkbox("Cascade Tint", &tint)) {
            edit().visualizeCascades = tint;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Tints lit pixels by active cascade index (0..3).");
        }
    }

    if (curEnabled && ImGui::CollapsingHeader("Advanced")) {
        if (curIsCsm) {
            float blend = cur().cascadeBlendFraction;
            if (ImGui::SliderFloat("Cascade Blend", &blend, 0.0F, 0.40F, "%.2f")) {
                edit().cascadeBlendFraction = blend;
            }
            drawConfigKeyContext("r.shadow.cascadeBlend", input, actions);

            float fade = cur().farFadeFraction;
            if (ImGui::SliderFloat("Far Fade", &fade, 0.0F, 0.40F, "%.2f")) {
                edit().farFadeFraction = fade;
            }

            float nBiasTex = cur().csmNormalBiasTexels;
            if (ImGui::SliderFloat("Normal Bias (texels)", &nBiasTex, 0.0F, 8.0F, "%.2f")) {
                edit().csmNormalBiasTexels = nBiasTex;
            }
            drawConfigKeyContext("r.shadow.normalBias", input, actions);
        } else {
            float nBiasM = cur().normalBias;
            if (ImGui::SliderFloat("Normal Bias (m)", &nBiasM, 0.0F, 0.25F, "%.4f m")) {
                edit().normalBias = nBiasM;
            }
        }
        float dBias = cur().depthBias;
        if (ImGui::SliderFloat("Depth Bias##shadow", &dBias, 0.0F, 0.01F, "%.5f")) {
            edit().depthBias = dBias;
        }
        drawConfigKeyContext("r.shadow.depthBias", input, actions);
    }

    if (curIsCsm && ImGui::CollapsingHeader("Diagnostics")) {
        bool freezeFrustum = cur().freezeFrustum;
        if (ImGui::Checkbox("Freeze Shadow Frustum", &freezeFrustum)) {
            edit().freezeFrustum = freezeFrustum;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Lock shadow cascades to the current camera frustum for inspection.");
        }
        if (curIsAdaptive) {
            bool freezeAdaptive = cur().freezeAdaptiveRange;
            if (ImGui::Checkbox("Freeze Adaptive Range", &freezeAdaptive)) {
                edit().freezeAdaptiveRange = freezeAdaptive;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "Lock the adaptive depth range and cascade splits while inspecting the scene "
                    "(non-persistent debug state).");
            }
        }
        constexpr std::array<const char*, 4u> kLayerLabels{
            "Layer 1 / 4 (Near)", "Layer 2 / 4", "Layer 3 / 4", "Layer 4 / 4 (Far)"};
        int layerIdx = static_cast<int>(cur().debugLayer < 4u ? cur().debugLayer : 0u);
        if (ImGui::Combo(
                "Shadow Depth Layer",
                &layerIdx,
                kLayerLabels.data(),
                static_cast<int>(kLayerLabels.size()))) {
            edit().debugLayer = static_cast<std::uint32_t>(layerIdx);
        }
    }

    ImGui::PopID();
}

} // namespace ar::app
