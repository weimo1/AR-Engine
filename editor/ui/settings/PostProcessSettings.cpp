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

void drawBloomSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_bloom");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    bool enabled = cur().bloom.enabled;
    if (ImGui::Checkbox("Enable Bloom (HDR Multi-Mip)", &enabled)) {
        edit().bloom.enabled = enabled;
    }
    drawConfigKeyContext("r.bloom.enabled", input, actions);

    if (cur().bloom.enabled) {
        float threshold = cur().bloom.threshold;
        if (ImGui::SliderFloat("Threshold", &threshold, 0.0F, 5.0F, "%.2f")) {
            edit().bloom.threshold = threshold;
        }
        drawConfigKeyContext("r.bloom.threshold", input, actions);

        float intensity = cur().bloom.intensity;
        if (ImGui::SliderFloat("Intensity", &intensity, 0.0F, 2.0F, "%.2f")) {
            edit().bloom.intensity = intensity;
        }
        drawConfigKeyContext("r.bloom.intensity", input, actions);

        if (ImGui::CollapsingHeader("Advanced", ImGuiTreeNodeFlags_DefaultOpen)) {
            float knee = cur().bloom.knee;
            if (ImGui::SliderFloat("Soft Knee", &knee, 0.0F, 1.0F, "%.2f")) {
                edit().bloom.knee = knee;
            }
            drawConfigKeyContext("r.bloom.knee", input, actions);

            int mips = static_cast<int>(cur().bloom.mipCount);
            if (ImGui::SliderInt("Mip Chain Levels", &mips, 1, 8)) {
                edit().bloom.mipCount = static_cast<std::uint32_t>(mips);
            }
            drawConfigKeyContext("r.bloom.mipCount", input, actions);
        }
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    drawPipelineStageRow(
        "Bloom Down/Upsample",
        cur().bloom.enabled,
        input.gpuTimings.bloomMs,
        input.gpuTimings.available,
        "off");

    drawVisualizationStrip(ctx, input, actions, {ViewModeId::GBufferEmissive}, "bloom_vis");

    ImGui::PopID();
}

void drawColorExposureSettingsPage(
    EditorPanelContext& /*ctx*/, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_color_exposure");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    float exposure = actions.requestedExposureEV.value_or(input.activeExposureEV);
    if (ImGui::SliderFloat("Exposure (EV)", &exposure, -4.0F, 4.0F, "%.2f")) {
        actions.requestedExposureEV = exposure;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("0.0##reset_ev")) {
        actions.requestedExposureEV = 0.F;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Reset exposure to 0.0 EV");
    }

    constexpr std::array<const char*, render::kToneMapModeCount> kToneMapLabels{
        "ACES Filmic", "AgX", "Reinhard", "Khronos PBR Neutral"};
    int tmIdx = static_cast<int>(cur().toneMapping.mode);
    if (ImGui::Combo(
            "Tone Mapping",
            &tmIdx,
            kToneMapLabels.data(),
            static_cast<int>(kToneMapLabels.size()))) {
        edit().toneMapping.mode = static_cast<render::ToneMapMode>(tmIdx);
    }
    drawConfigKeyContext("r.tonemap.mode", input, actions);

    ImGui::SeparatorText("Pipeline & GPU Timing");
    drawPipelineStageRow(
        "Display & ToneMap", true, input.gpuTimings.displayMs, input.gpuTimings.available);
    ImGui::TextDisabled(
        "Active Curve: %s", kToneMapLabels[static_cast<std::size_t>(cur().toneMapping.mode)]);

    ImGui::PopID();
}

void drawSharpenSettingsPage(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_sharpen");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    constexpr std::array<const char*, render::kSharpenModeCount> kSharpenLabels{
        "Off", "Unsharp Mask (Ref)", "AMD CAS", "AMD RCAS"};
    const bool sharpDisabled = !input.sharpenSupport.supported;
    if (sharpDisabled) {
        ImGui::BeginDisabled();
    }
    int sharpIdx = static_cast<int>(cur().sharpen.mode);
    if (ImGui::Combo(
            sharpDisabled ? "Sharpen Mode (Unavailable)" : "Sharpen Mode",
            &sharpIdx,
            kSharpenLabels.data(),
            static_cast<int>(kSharpenLabels.size()))) {
        edit().sharpen.mode = static_cast<render::SharpenMode>(sharpIdx);
    }
    if (sharpDisabled) {
        ImGui::EndDisabled();
        ImGui::TextColored(
            ImVec4(0.95F, 0.72F, 0.35F, 1.0F),
            "Unavailable: %s",
            input.sharpenSupport.reason.empty() ? "device lacks compute sharpen support"
                                                : input.sharpenSupport.reason.c_str());
    }

    if (cur().sharpen.mode != render::SharpenMode::Off) {
        float strength = cur().sharpen.strength;
        if (ImGui::SliderFloat("Strength", &strength, 0.0F, 1.0F, "%.2f")) {
            edit().sharpen.strength = strength;
        }
        ImGui::TextDisabled("Runs on Display branch only; never fed back into TAA history.");
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    drawPipelineStageRow(
        "Adaptive Sharpen",
        cur().sharpen.active(),
        input.gpuTimings.sharpenMs,
        input.gpuTimings.available,
        "off");

    drawVisualizationStrip(
        ctx,
        input,
        actions,
        {ViewModeId::SharpenDelta, ViewModeId::SharpenLocalContrast},
        "sharpen_vis");

    ImGui::PopID();
}

void drawShaderLabSettingsPage(
    EditorPanelContext& /*ctx*/, const EditorFrameInput& input, EditorFrameActions& actions) {
    ImGui::PushID("settings_shader_lab");

    const auto cur = [&]() -> const render::PostProcessSettings& {
        return currentPostProcess(input, actions);
    };
    const auto edit = [&]() -> render::PostProcessSettings& {
        return ensurePostProcessEdit(input, actions);
    };

    ImGui::TextDisabled("Isolated experimental shader parameters (session-only).");
    bool enabled = cur().shaderLab.enabled;
    if (ImGui::Checkbox("Enable Shader Lab", &enabled)) {
        edit().shaderLab.enabled = enabled;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Reset Defaults")) {
        edit().shaderLab.values = {0.5F, 1.5F, 0.15F, 0.65F, 0.0F, 0.0F, 0.0F, 0.0F};
    }

    constexpr std::array<const char*, 8> kLabLabels{
        "P0 Threshold", "P1 Bright Gain", "P2 Dim Scale", "P3 Tint Mix", "P4", "P5", "P6", "P7"};
    for (std::size_t i = 0u; i < cur().shaderLab.values.size(); ++i) {
        float val = cur().shaderLab.values[i];
        if (ImGui::DragFloat(kLabLabels[i], &val, 0.02F)) {
            edit().shaderLab.values[i] = val;
        }
    }

    ImGui::PopID();
}

} // namespace ar::app
