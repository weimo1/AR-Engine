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

void drawAntiAliasingSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_aa");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    constexpr std::array<const char*, render::kAntiAliasingModeCount> kAaModeLabels{
        "Off", "FXAA (Edge Antialiasing)", "Native TAA"};
    int aaModeIdx = static_cast<int>(cur().resolvedAntiAliasingMode());
    if (ImGui::Combo(
            "Anti-Aliasing Mode",
            &aaModeIdx,
            kAaModeLabels.data(),
            static_cast<int>(kAaModeLabels.size()))) {
        const auto nextMode = static_cast<render::AntiAliasingMode>(aaModeIdx);
        auto& dst = edit();
        dst.aaMode = nextMode;
        dst.fxaa.enabled = (nextMode == render::AntiAliasingMode::Fxaa);
    }
    drawConfigKeyContext("r.aa.mode", input, actions);

    const auto activeAa = cur().resolvedAntiAliasingMode();
    if (activeAa == render::AntiAliasingMode::Taa) {
        float baseW = cur().taa.baseHistoryWeight;
        if (ImGui::SliderFloat("Base History Weight", &baseW, 0.0F, 0.98F, "%.2f")) {
            auto& dst = edit().taa;
            dst.baseHistoryWeight = baseW;
            if (dst.minHistoryWeight > dst.baseHistoryWeight) {
                dst.minHistoryWeight = dst.baseHistoryWeight;
            }
        }
        float reactive = cur().taa.reactiveStrength;
        if (ImGui::SliderFloat("Reactive Strength", &reactive, 0.0F, 1.0F, "%.2f")) {
            edit().taa.reactiveStrength = reactive;
        }
    } else if (activeAa == render::AntiAliasingMode::Fxaa) {
        float subpix = cur().fxaa.subpixelQuality;
        if (ImGui::SliderFloat("Subpixel Quality", &subpix, 0.0F, 1.0F, "%.2f")) {
            edit().fxaa.subpixelQuality = subpix;
        }
        float contrast = cur().fxaa.contrastThreshold;
        if (ImGui::SliderFloat("Contrast Threshold", &contrast, 0.0F, 0.2F, "%.3f")) {
            edit().fxaa.contrastThreshold = contrast;
        }
        float rel = cur().fxaa.relativeThreshold;
        if (ImGui::SliderFloat("Relative Threshold", &rel, 0.0F, 0.5F, "%.3f")) {
            edit().fxaa.relativeThreshold = rel;
        }
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    drawPipelineStageRow(
        "TAA Resolve",
        activeAa == render::AntiAliasingMode::Taa,
        input.gpuTimings.taaMs,
        input.gpuTimings.available,
        "off");
    drawPipelineStageRow(
        "FXAA",
        activeAa == render::AntiAliasingMode::Fxaa,
        input.gpuTimings.fxaaMs,
        input.gpuTimings.available,
        "off");
    if (input.mainViewHistoryStats.exists) {
        const auto& hs = input.mainViewHistoryStats;
        ImGui::TextDisabled(
            "History: %s | Age: %llu | Jitter Phase: %u | VRAM: %.2f MiB",
            hs.hasValidHistory ? "Valid" : "Resetting",
            static_cast<unsigned long long>(hs.historyAge),
            hs.nextJitterPhase,
            static_cast<double>(hs.estimatedVramBytes) / (1024.0 * 1024.0));
    }

    drawVisualizationStrip(
        ctx,
        input,
        actions,
        {ViewModeId::MotionDirection,
         ViewModeId::MotionMagnitude,
         ViewModeId::MotionInvalid,
         ViewModeId::TaaResolvedColor,
         ViewModeId::TaaDisocclusionMask,
         ViewModeId::TaaRejectReason,
         ViewModeId::TaaHistoryWeight,
         ViewModeId::TaaReactiveMask},
        "aa_primary_vis");

    if (cur().resolvedAntiAliasingMode() == render::AntiAliasingMode::Taa &&
        ImGui::CollapsingHeader("Advanced")) {
        constexpr std::array<const char*, 5> kClipLabels{
            "None", "RGB Clamp", "YCoCg Clamp", "YCoCg AABB Clip", "Variance Clip"};
        int clipIdx = static_cast<int>(cur().taa.clipMode);
        if (ImGui::Combo(
                "Neighborhood Clip",
                &clipIdx,
                kClipLabels.data(),
                static_cast<int>(kClipLabels.size()))) {
            edit().taa.clipMode = static_cast<render::TaaClipMode>(clipIdx);
        }
        if (cur().taa.clipMode == render::TaaClipMode::VarianceClip) {
            float gamma = cur().taa.varianceGamma;
            if (ImGui::SliderFloat("Variance Gamma", &gamma, 0.25F, 4.0F, "%.2f")) {
                edit().taa.varianceGamma = gamma;
            }
        }

        constexpr std::array<const char*, 3> kDilLabels{"Center", "Cross 5-Tap", "Box 3x3"};
        int dilIdx = static_cast<int>(cur().taa.velocityDilation);
        if (ImGui::Combo(
                "Velocity Dilation",
                &dilIdx,
                kDilLabels.data(),
                static_cast<int>(kDilLabels.size()))) {
            edit().taa.velocityDilation = static_cast<render::TaaVelocityDilation>(dilIdx);
        }

        constexpr std::array<const char*, 2> kHistFilterLabels{"Bilinear", "Catmull-Rom 5-Tap"};
        int hfIdx = static_cast<int>(cur().taa.historyFilter);
        if (ImGui::Combo(
                "History Filter",
                &hfIdx,
                kHistFilterLabels.data(),
                static_cast<int>(kHistFilterLabels.size()))) {
            edit().taa.historyFilter = static_cast<render::TaaHistoryFilter>(hfIdx);
        }

        bool adaptiveW = cur().taa.adaptiveWeight;
        if (ImGui::Checkbox("Adaptive History Weight", &adaptiveW)) {
            edit().taa.adaptiveWeight = adaptiveW;
        }
        bool depthDis = cur().taa.depthDisocclusion;
        if (ImGui::Checkbox("Depth Disocclusion Check", &depthDis)) {
            edit().taa.depthDisocclusion = depthDis;
        }
        bool skyReproj = cur().taa.skyRotationReprojection;
        if (ImGui::Checkbox("Sky Rotation Reprojection", &skyReproj)) {
            edit().taa.skyRotationReprojection = skyReproj;
        }
        bool karis = cur().taa.karisWeighting;
        if (ImGui::Checkbox("Karis HDR Weighting", &karis)) {
            edit().taa.karisWeighting = karis;
        }
    }

    if (ImGui::CollapsingHeader("Diagnostics (Jitter & Motion)")) {
        bool jitterEn = cur().temporal.jitterEnabled;
        if (ImGui::Checkbox("Camera Jitter (Halton 2,3)", &jitterEn)) {
            edit().temporal.jitterEnabled = jitterEn;
        }
        if (cur().temporal.jitterEnabled || cur().usesTaa()) {
            bool jitterPaused = cur().temporal.jitterPaused;
            if (ImGui::Checkbox("Pause Jitter", &jitterPaused)) {
                edit().temporal.jitterPaused = jitterPaused;
            }
            int lockedPhase = cur().temporal.fixedJitterPhase.has_value()
                                  ? static_cast<int>(*cur().temporal.fixedJitterPhase)
                                  : -1;
            if (ImGui::SliderInt(
                    "Lock Phase (-1 Auto)",
                    &lockedPhase,
                    -1,
                    static_cast<int>(cur().temporal.jitterPeriod) - 1)) {
                if (lockedPhase < 0) {
                    edit().temporal.fixedJitterPhase.reset();
                } else {
                    edit().temporal.fixedJitterPhase = static_cast<std::uint32_t>(lockedPhase);
                }
            }
        }
        if (cur().usesTaa()) {
            ImGui::TextDisabled("Additional TAA views available in the Scene View toolbar:");
            drawVisualizationStrip(
                ctx,
                input,
                actions,
                {ViewModeId::TaaCurrentReconstructed,
                 ViewModeId::TaaReprojectedHistory,
                 ViewModeId::TaaHistoryDifference,
                 ViewModeId::TaaPreClipHistory,
                 ViewModeId::TaaPostClipHistory,
                 ViewModeId::TaaClipMagnitude,
                 ViewModeId::TaaDilatedVelocity,
                 ViewModeId::TaaDepthDifference},
                "aa_extra_vis");
        }
    }

    ImGui::PopID();
}

} // namespace ar::app
