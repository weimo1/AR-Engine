#include "editor/ui/settings/SettingsCommon.h"

#include <array>

#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4100 4127 4244 4324 4458 4505)
#endif
#include <imgui.h>
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace ar::app {

void drawGtaoSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_gtao");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    bool gtaoEnabled = cur().gtao.enabled;
    if (ImGui::Checkbox("Enable GTAO (Screen-Space AO)", &gtaoEnabled)) {
        edit().gtao.enabled = gtaoEnabled;
    }
    drawConfigKeyContext("r.gtao.enabled", input, actions);

    if (cur().gtao.enabled) {
        constexpr const char* kBudgets[] = {
            "High (32 samples)", "Balanced (18 samples)", "Fast Radial (16 samples)"};
        int sampling = static_cast<int>(cur().gtao.sampling);
        if (ImGui::Combo("Quality / Samples", &sampling, kBudgets, IM_ARRAYSIZE(kBudgets))) {
            edit().gtao.sampling = static_cast<render::GtaoSampling>(sampling);
        }
        drawConfigKeyContext("r.gtao.sampling", input, actions);

        float radius = cur().gtao.radiusMeters;
        if (ImGui::SliderFloat("Radius (m)", &radius, 0.1F, 4.0F, "%.2f m")) {
            edit().gtao.radiusMeters = radius;
        }
        drawConfigKeyContext("r.gtao.radiusMeters", input, actions);

        float strength = cur().gtao.strength;
        if (ImGui::SliderFloat("Strength", &strength, 0.0F, 3.0F, "%.2f")) {
            edit().gtao.strength = strength;
        }
        drawConfigKeyContext("r.gtao.strength", input, actions);

        float falloff = cur().gtao.falloff;
        if (ImGui::SliderFloat("Falloff", &falloff, 0.0F, 0.95F, "%.2f")) {
            edit().gtao.falloff = falloff;
        }
        drawConfigKeyContext("r.gtao.falloff", input, actions);
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    const bool gtaoActive = cur().gtao.active();
    const char* inactiveReason = cur().gtao.enabled ? "strength = 0" : "off";
    drawPipelineStageRow(
        "1. Depth Prefilter",
        gtaoActive && cur().gtao.depthMips,
        input.gpuTimings.gtaoDepthMs,
        input.gpuTimings.available,
        gtaoActive ? "direct D32" : inactiveReason);
    drawPipelineStageRow(
        "2. GTAO Evaluate",
        gtaoActive,
        input.gpuTimings.gtaoMainMs,
        input.gpuTimings.available,
        inactiveReason);
    drawPipelineStageRow(
        "3. Spatial Filter",
        gtaoActive,
        input.gpuTimings.gtaoBlurMs,
        input.gpuTimings.available,
        inactiveReason);
    drawPipelineStageRow(
        "4. Temporal Filter",
        gtaoActive && cur().gtao.temporalEnabled,
        input.gpuTimings.gtaoTemporalMs,
        input.gpuTimings.available,
        inactiveReason);
    drawPipelineStageRow(
        "GTAO Total",
        gtaoActive,
        input.gpuTimings.gtaoTotalMs,
        input.gpuTimings.available,
        inactiveReason);

    drawVisualizationStrip(
        ctx,
        input,
        actions,
        {ViewModeId::GtaoRaw,
         ViewModeId::GtaoSpatial,
         ViewModeId::GtaoTemporal,
         ViewModeId::GtaoHistoryWeight,
         ViewModeId::GtaoRejectReason},
        "gtao_vis");

    if (cur().gtao.enabled && ImGui::CollapsingHeader("Advanced")) {
        bool depthMips = cur().gtao.depthMips;
        if (ImGui::Checkbox("Prefilter Depth Mips", &depthMips)) {
            edit().gtao.depthMips = depthMips;
        }
        drawConfigKeyContext("r.gtao.depthMips", input, actions);

        if (cur().gtao.depthMips) {
            const char* depthBackendLabel =
                cur().gtao.depthBackend == render::GtaoDepthBackend::Compute
                    ? "Compute (Single Dispatch)"
                    : "Raster (Fragment)";
            if (ImGui::BeginCombo("Depth Prefilter Backend", depthBackendLabel)) {
                const bool rasterSel =
                    (cur().gtao.depthBackend == render::GtaoDepthBackend::Raster);
                if (ImGui::Selectable("Raster (Fragment)", rasterSel) && !rasterSel) {
                    edit().gtao.depthBackend = render::GtaoDepthBackend::Raster;
                }
                const bool computeSel =
                    (cur().gtao.depthBackend == render::GtaoDepthBackend::Compute);
                const bool computeDisabled = !input.gtaoDepthComputeSupport.supported;
                if (ImGui::Selectable(
                        computeDisabled ? "Compute (Unavailable)" : "Compute (Single Dispatch)",
                        computeSel,
                        computeDisabled ? ImGuiSelectableFlags_Disabled
                                        : ImGuiSelectableFlags_None) &&
                    !computeSel) {
                    edit().gtao.depthBackend = render::GtaoDepthBackend::Compute;
                }
                ImGui::EndCombo();
            }
            if (!input.gtaoDepthComputeSupport.supported) {
                const std::string safeReason = sanitizeDisplayUtf8(
                    input.gtaoDepthComputeSupport.reason.empty()
                        ? "Device lacks R32Float storage image support"
                        : input.gtaoDepthComputeSupport.reason,
                    160u);
                ImGui::TextColored(
                    ImVec4(0.95F, 0.72F, 0.35F, 1.0F),
                    "Compute Depth Unavailable: %s",
                    safeReason.c_str());
            }
            bool smoothLod = cur().gtao.smoothDepthLod;
            if (ImGui::Checkbox("Smooth Depth LOD", &smoothLod)) {
                edit().gtao.smoothDepthLod = smoothLod;
            }
        }

        const char* evalLabel = cur().gtao.evalBackend == render::GtaoEvalBackend::Compute
                                    ? "Compute (8x8)"
                                    : "Fragment";
        if (ImGui::BeginCombo("Evaluate Backend", evalLabel)) {
            const bool fragSel = (cur().gtao.evalBackend == render::GtaoEvalBackend::Fragment);
            if (ImGui::Selectable("Fragment", fragSel) && !fragSel) {
                edit().gtao.evalBackend = render::GtaoEvalBackend::Fragment;
            }
            const bool compSel = (cur().gtao.evalBackend == render::GtaoEvalBackend::Compute);
            const bool compDisabled = !input.gtaoComputeSupport.supported;
            if (ImGui::Selectable(
                    compDisabled ? "Compute (Unavailable)" : "Compute (8x8)",
                    compSel,
                    compDisabled ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None) &&
                !compSel) {
                edit().gtao.evalBackend = render::GtaoEvalBackend::Compute;
            }
            ImGui::EndCombo();
        }

        constexpr const char* kBlurLabels[] = {
            "Fragment (5x5)",
            "Compute Direct (8x8)",
            "Compute Shared (8x8 / 2.8 KB)",
            "Compute Shared (16x16 / 7.8 KB)"};
        const int blurCur = static_cast<int>(cur().gtao.blurBackend);
        if (ImGui::BeginCombo("Spatial Blur Backend", kBlurLabels[blurCur])) {
            for (int idx = 0; idx < IM_ARRAYSIZE(kBlurLabels); ++idx) {
                const bool sel = (blurCur == idx);
                const bool disabled = (idx > 0) && !input.gtaoComputeSupport.supported;
                if (ImGui::Selectable(
                        kBlurLabels[idx],
                        sel,
                        disabled ? ImGuiSelectableFlags_Disabled : ImGuiSelectableFlags_None) &&
                    !sel) {
                    edit().gtao.blurBackend = static_cast<render::GtaoBlurBackend>(idx);
                }
            }
            ImGui::EndCombo();
        }

        constexpr const char* kThicknessModes[] = {
            "None (Baseline)", "Horizon Decay", "View-Z Compensation"};
        int modeIdx = static_cast<int>(cur().gtao.thicknessMode);
        if (ImGui::Combo(
                "Thin Occluder Mode", &modeIdx, kThicknessModes, IM_ARRAYSIZE(kThicknessModes))) {
            auto& dst = edit().gtao;
            dst.thicknessMode = static_cast<render::GtaoThicknessMode>(modeIdx);
            if (dst.thicknessMode == render::GtaoThicknessMode::FlowerDecay &&
                dst.thicknessHeuristic <= 0.0F) {
                dst.thicknessHeuristic = 0.35F;
            } else if (
                dst.thicknessMode == render::GtaoThicknessMode::XeGtaoCompensation &&
                dst.thicknessHeuristic <= 0.0F) {
                dst.thicknessHeuristic = 1.0F;
            }
        }
        if (cur().gtao.thicknessMode != render::GtaoThicknessMode::None) {
            const float maxVal =
                cur().gtao.thicknessMode == render::GtaoThicknessMode::FlowerDecay ? 1.0F : 4.0F;
            const char* label = cur().gtao.thicknessMode == render::GtaoThicknessMode::FlowerDecay
                                    ? "Horizon Decay"
                                    : "Thickness Compensation";
            float heuristic = cur().gtao.thicknessHeuristic;
            if (ImGui::SliderFloat(label, &heuristic, 0.0F, maxVal, "%.2f")) {
                edit().gtao.thicknessHeuristic = heuristic;
            }
        }

        constexpr std::array<std::uint32_t, 3> kRadiusCaps{64u, 128u, 256u};
        constexpr const char* kRadiusLabels[] = {"64 px (Baseline)", "128 px", "256 px"};
        int capIdx = cur().gtao.maxScreenRadiusPx >= 256u
                         ? 2
                         : (cur().gtao.maxScreenRadiusPx >= 128u ? 1 : 0);
        if (ImGui::Combo(
                "Max Search Radius", &capIdx, kRadiusLabels, IM_ARRAYSIZE(kRadiusLabels))) {
            edit().gtao.maxScreenRadiusPx = kRadiusCaps[static_cast<std::size_t>(capIdx)];
        }
    }

    if (cur().gtao.enabled && ImGui::CollapsingHeader("Temporal & Diagnostics")) {
        const bool temporalDisabled = !input.gtaoTemporalSupport.supported;
        if (temporalDisabled) {
            ImGui::BeginDisabled();
        }
        bool temporalEnabled = cur().gtao.temporalEnabled;
        if (ImGui::Checkbox(
                temporalDisabled ? "Temporal Accumulation (Unavailable)" : "Temporal Accumulation",
                &temporalEnabled)) {
            edit().gtao.temporalEnabled = temporalEnabled;
        }
        if (temporalDisabled) {
            ImGui::EndDisabled();
        }
        if (cur().gtao.temporalEnabled) {
            ImGui::TextDisabled("24-Phase Sampling active (required by accumulation)");
            bool adaptiveWeight = cur().gtao.temporalAdaptiveWeight;
            if (ImGui::Checkbox("Adaptive History Weight", &adaptiveWeight)) {
                edit().gtao.temporalAdaptiveWeight = adaptiveWeight;
            }
            float histWeight = cur().gtao.temporalHistoryWeight;
            if (ImGui::SliderFloat("History Weight", &histWeight, 0.0F, 0.96F, "%.2f")) {
                auto& dst = edit().gtao;
                dst.temporalHistoryWeight = histWeight;
                if (dst.temporalMinHistoryWeight > dst.temporalHistoryWeight) {
                    dst.temporalMinHistoryWeight = dst.temporalHistoryWeight;
                }
            }
            float varGamma = cur().gtao.temporalVarianceGamma;
            if (ImGui::SliderFloat("Variance Gamma", &varGamma, 0.25F, 4.0F, "%.2f")) {
                edit().gtao.temporalVarianceGamma = varGamma;
            }
        } else {
            bool temporalSampling = cur().gtao.temporalSampling;
            if (ImGui::Checkbox("24-Phase Temporal Sampling", &temporalSampling)) {
                edit().gtao.temporalSampling = temporalSampling;
            }
        }

        if (cur().gtao.usesTemporalSampling()) {
            bool paused = cur().gtao.temporalPhasePaused;
            if (ImGui::Checkbox("Pause AO Phase", &paused)) {
                edit().gtao.temporalPhasePaused = paused;
            }
            bool hasFixedPhase = cur().gtao.fixedTemporalPhase.has_value();
            if (ImGui::Checkbox("Lock AO Phase", &hasFixedPhase)) {
                if (hasFixedPhase) {
                    edit().gtao.fixedTemporalPhase = 0u;
                } else {
                    edit().gtao.fixedTemporalPhase.reset();
                }
            }
            if (cur().gtao.fixedTemporalPhase.has_value()) {
                if (ImGui::Button("Step Phase")) {
                    auto& dst = edit().gtao;
                    dst.fixedTemporalPhase = (dst.fixedTemporalPhase.value_or(0u) + 1u) % 24u;
                }
                int fixed = static_cast<int>(*cur().gtao.fixedTemporalPhase);
                if (ImGui::SliderInt("AO Phase [0..23]", &fixed, 0, 23)) {
                    edit().gtao.fixedTemporalPhase = static_cast<std::uint32_t>(fixed);
                }
            }
        }
    }

    ImGui::PopID();
}

} // namespace ar::app
