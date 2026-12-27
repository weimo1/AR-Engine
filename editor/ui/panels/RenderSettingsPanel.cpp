#include "runtime/PresentationTypes.h"
#include "editor/ui/panels/RenderSettingsPanel.h"
#include "editor/core/commands/SceneNodeCommands.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <numbers>
#include <string>
#include <utility>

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

constexpr float kPi = std::numbers::pi_v<float>;
constexpr float kDegToRad = kPi / 180.F;
constexpr float kRadToDeg = 180.F / kPi;

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

void directionToAngles(
    const std::array<float, 3>& dir, float& azimuthDeg, float& elevationDeg) noexcept {
    const float sx = -dir[0];
    const float sy = -dir[1];
    const float sz = -dir[2];
    const float len = std::sqrt(sx * sx + sy * sy + sz * sz);
    if (len <= 1e-6F) {
        azimuthDeg = 35.F;
        elevationDeg = 55.F;
        return;
    }
    const float nx = sx / len;
    const float ny = std::clamp(sy / len, -1.F, 1.F);
    const float nz = sz / len;
    elevationDeg = std::asin(ny) * kRadToDeg;
    azimuthDeg = std::atan2(nx, nz) * kRadToDeg;
}

std::array<float, 3> anglesToDirection(float azimuthDeg, float elevationDeg) noexcept {
    const float az = azimuthDeg * kDegToRad;
    const float el = std::clamp(elevationDeg, 5.F, 89.F) * kDegToRad;
    const float cosEl = std::cos(el);
    const float sx = std::sin(az) * cosEl;
    const float sy = std::sin(el);
    const float sz = std::cos(az) * cosEl;
    return {-sx, -sy, -sz};
}

} // namespace

void RenderSettingsPanel::onDraw(
    EditorPanelContext& ctx, const EditorFrameInput& input, EditorFrameActions& actions) {
    if (!ctx.prefs.panels.renderSettings) {
        return;
    }
    if (ImGui::Begin("Render Settings", &ctx.prefs.panels.renderSettings)) {
        ImGui::SeparatorText("Sky & Environment");
        {
            if (!m_hdrPathInitialized && !input.defaultHdrPath.empty()) {
                const std::string defUtf8 = pathToUtf8(input.defaultHdrPath);
                std::snprintf(m_hdrPathBuf.data(), m_hdrPathBuf.size(), "%s", defUtf8.c_str());
                m_hdrPathInitialized = true;
            }
            const auto& env = input.environmentStatus;
            const char* stateLabel = "Idle";
            switch (env.state) {
            case runtime::EnvironmentLoadState::Idle:
                stateLabel = "Idle";
                break;
            case runtime::EnvironmentLoadState::Loading:
                stateLabel = "Loading...";
                break;
            case runtime::EnvironmentLoadState::Applied:
                stateLabel = "Applied";
                break;
            case runtime::EnvironmentLoadState::Cancelled:
                stateLabel = "Cancelled";
                break;
            case runtime::EnvironmentLoadState::Failed:
                stateLabel = "Failed";
                break;
            }
            ImGui::Text(
                "Env: %s (%s)",
                stateLabel,
                env.sourceLabel.empty() ? "default" : env.sourceLabel.c_str());
            if (env.sourceWidth > 0u && env.sourceHeight > 0u) {
                ImGui::TextDisabled(
                    "HDR %ux%u%s | D:%.1fms B:%.1fms P:%.1fms",
                    env.sourceWidth,
                    env.sourceHeight,
                    env.downscaled ? " [Downscaled]" : "",
                    env.lastDecodeMs,
                    env.lastBakeMs,
                    env.lastPublishMs);
            } else if (env.lastBakeMs > 0.0 || env.lastPublishMs > 0.0) {
                ImGui::TextDisabled(
                    "Bake:%.1fms Publish:%.1fms", env.lastBakeMs, env.lastPublishMs);
            }
            if (env.state == runtime::EnvironmentLoadState::Failed && !env.errorMessage.empty()) {
                const std::string safeErr = sanitizeDisplayUtf8(env.errorMessage, 160u);
                ImGui::TextColored(
                    ImVec4(0.96F, 0.42F, 0.42F, 1.F),
                    "Env Error [%s]: %s",
                    env.errorStage.c_str(),
                    safeErr.c_str());
            }

            runtime::SkySettings sky = input.activeSkySettings;
            bool skyChanged = false;
            skyChanged |= ImGui::Checkbox("Render Skybox", &sky.renderSkybox);
            skyChanged |= ImGui::SliderFloat("Sky Intensity", &sky.intensity, 0.F, 8.F, "%.2f");
            float skyDeg = sky.rotationRadians * kRadToDeg;
            if (ImGui::SliderFloat("Sky Rotation", &skyDeg, -180.F, 180.F, "%.1f deg")) {
                sky.rotationRadians = skyDeg * kDegToRad;
                skyChanged = true;
            }
            if (skyChanged) {
                actions.requestedSkySettings = sky;
            }

            ImGui::InputText("HDR Path", m_hdrPathBuf.data(), m_hdrPathBuf.size());
            if (ImGui::Button("Load HDR")) {
                runtime::EnvironmentRequest req{};
                req.kind = runtime::EnvironmentSourceKind::HdrFile;
                req.hdrPath = std::filesystem::path(m_hdrPathBuf.data());
#ifdef NDEBUG
                req.bakeSettings.skyboxExtent = 1024u;
                req.bakeSettings.maxBakeBytes = 128u * 1024u * 1024u;
#else
                req.bakeSettings.skyboxExtent = 512u;
#endif
                runtime::SkySettings nextSky = sky;
                nextSky.renderSkybox = true;
                req.applySkySettings = nextSky;
                actions.requestedEnvironment = std::move(req);
            }
            ImGui::SameLine();
            if (ImGui::Button("Neutral Sky")) {
                runtime::EnvironmentRequest req{};
                req.kind = runtime::EnvironmentSourceKind::Preset;
                req.preset = render::EnvironmentPreset::Constant;
                runtime::SkySettings nextSky = sky;
                nextSky.renderSkybox = true;
                req.applySkySettings = nextSky;
                actions.requestedEnvironment = std::move(req);
            }
        }

        const auto drawKeyControls = [&](std::string_view key) {
            const auto* ksnap = input.renderConfig ? input.renderConfig->findKey(key) : nullptr;
            if (!ksnap) {
                return;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("[%s]", configValueSourceLabel(ksnap->source));
            if (ksnap->hasUserOverride || ksnap->hasSessionChange) {
                ImGui::SameLine();
                const std::string inheritId = "Inherit##" + ksnap->key;
                if (ImGui::SmallButton(inheritId.c_str())) {
                    actions.requestResetRenderKeyToInherited = ksnap->key;
                }
            }
            ImGui::SameLine();
            const std::string factoryId = "Factory##" + ksnap->key;
            if (ImGui::SmallButton(factoryId.c_str())) {
                actions.requestResetRenderKeyToFactory = ksnap->key;
            }
        };

        if (ImGui::CollapsingHeader("Post-Processing", ImGuiTreeNodeFlags_DefaultOpen)) {

            if (input.renderConfig && input.renderConfig->userIniCorrupted) {
                ImGui::TextColored(
                    ImVec4(0.96F, 0.42F, 0.42F, 1.F),
                    "user.ini is corrupted; save disabled until repaired or backed up.");
            } else if (input.renderConfig && input.renderConfig->hasUnsavedChanges) {
                ImGui::TextColored(
                    ImVec4(0.95F, 0.78F, 0.28F, 1.F),
                    "Unsaved render config changes (session-only until saved).");
            }
            if (ImGui::Button("Save Render Config")) {
                actions.requestSaveRenderConfig = true;
            }
            ImGui::SameLine();
            if (ImGui::Button("Export default.ini")) {
                actions.requestExportDefaultConfig = true;
            }
            ImGui::Separator();

            render::PostProcessSettings pp = input.activePostProcess;
            bool ppChanged = false;
            constexpr std::array<const char*, render::kToneMapModeCount> kToneMapLabels{
                "ACES Filmic", "AgX", "Reinhard", "Khronos PBR Neutral"};
            int tmIdx = static_cast<int>(pp.toneMapping.mode);
            if (ImGui::Combo(
                    "Tone Mapping",
                    &tmIdx,
                    kToneMapLabels.data(),
                    static_cast<int>(kToneMapLabels.size()))) {
                pp.toneMapping.mode = static_cast<render::ToneMapMode>(tmIdx);
                ppChanged = true;
            }
            drawKeyControls("r.tonemap.mode");
            ppChanged |= ImGui::Checkbox("GTAO (Screen-Space AO)", &pp.gtao.enabled);
            drawKeyControls("r.gtao.enabled");
            if (pp.gtao.enabled) {
                constexpr const char* budgets[] = {
                    "32 - Baseline (4 x 4)", "18 - Balanced (3 x 3)", "16 - Radial (2 x 4)"};
                int sampling = static_cast<int>(pp.gtao.sampling);
                if (ImGui::Combo("GTAO Samples", &sampling, budgets, IM_ARRAYSIZE(budgets))) {
                    pp.gtao.sampling = static_cast<render::GtaoSampling>(sampling);
                    ppChanged = true;
                }
                drawKeyControls("r.gtao.sampling");
                ppChanged |= ImGui::Checkbox("Prefilter Depth Mips", &pp.gtao.depthMips);
                drawKeyControls("r.gtao.depthMips");
                if (pp.gtao.depthMips) {
                    const char* currentBackendLabel =
                        pp.gtao.depthBackend == render::GtaoDepthBackend::Compute
                            ? "Compute (Single Dispatch)"
                            : "Raster (Fragment)";
                    if (ImGui::BeginCombo("Depth Prefilter Backend", currentBackendLabel)) {
                        const bool rasterSelected =
                            pp.gtao.depthBackend == render::GtaoDepthBackend::Raster;
                        if (ImGui::Selectable("Raster (Fragment)", rasterSelected)) {
                            if (!rasterSelected) {
                                pp.gtao.depthBackend = render::GtaoDepthBackend::Raster;
                                ppChanged = true;
                            }
                        }
                        if (rasterSelected) {
                            ImGui::SetItemDefaultFocus();
                        }

                        const bool computeSelected =
                            pp.gtao.depthBackend == render::GtaoDepthBackend::Compute;
                        const bool computeDisabled = !input.gtaoDepthComputeSupport.supported;
                        if (ImGui::Selectable(
                                computeDisabled ? "Compute (Unavailable)"
                                                : "Compute (Single Dispatch)",
                                computeSelected,
                                computeDisabled ? ImGuiSelectableFlags_Disabled
                                                : ImGuiSelectableFlags_None)) {
                            if (!computeSelected) {
                                pp.gtao.depthBackend = render::GtaoDepthBackend::Compute;
                                ppChanged = true;
                            }
                        }
                        if (computeSelected) {
                            ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Switch between multi-pass Fragment and single-dispatch Compute "
                            "depth pyramid prefiltering. Session only.");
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

                    ppChanged |= ImGui::Checkbox("Smooth Depth LOD", &pp.gtao.smoothDepthLod);
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip(
                            "Blend horizon angles near mip transitions. Session only.");
                    }
                }
                {
                    const char* evalLabel = pp.gtao.evalBackend == render::GtaoEvalBackend::Compute
                                                ? "Compute (8x8)"
                                                : "Fragment";
                    if (ImGui::BeginCombo("GTAO Evaluate Backend", evalLabel)) {
                        const bool fragSel =
                            pp.gtao.evalBackend == render::GtaoEvalBackend::Fragment;
                        if (ImGui::Selectable("Fragment", fragSel) && !fragSel) {
                            pp.gtao.evalBackend = render::GtaoEvalBackend::Fragment;
                            ppChanged = true;
                        }
                        const bool compSel =
                            pp.gtao.evalBackend == render::GtaoEvalBackend::Compute;
                        const bool compDisabled = !input.gtaoComputeSupport.supported;
                        if (ImGui::Selectable(
                                compDisabled ? "Compute (Unavailable)" : "Compute (8x8)",
                                compSel,
                                compDisabled ? ImGuiSelectableFlags_Disabled
                                             : ImGuiSelectableFlags_None) &&
                            !compSel) {
                            pp.gtao.evalBackend = render::GtaoEvalBackend::Compute;
                            ppChanged = true;
                        }
                        ImGui::EndCombo();
                    }
                    constexpr const char* kBlurLabels[] = {
                        "Fragment (5x5)",
                        "Compute Direct (8x8)",
                        "Compute Shared (8x8 / 2.8KB)",
                        "Compute Shared (16x16 / 7.8KB)"};
                    const int blurCur = static_cast<int>(pp.gtao.blurBackend);
                    if (ImGui::BeginCombo("GTAO Blur Backend", kBlurLabels[blurCur])) {
                        for (int idx = 0; idx < IM_ARRAYSIZE(kBlurLabels); ++idx) {
                            const bool sel = (blurCur == idx);
                            const bool disabled = (idx > 0) && !input.gtaoComputeSupport.supported;
                            if (ImGui::Selectable(
                                    kBlurLabels[idx],
                                    sel,
                                    disabled ? ImGuiSelectableFlags_Disabled
                                             : ImGuiSelectableFlags_None) &&
                                !sel) {
                                pp.gtao.blurBackend = static_cast<render::GtaoBlurBackend>(idx);
                                ppChanged = true;
                            }
                        }
                        ImGui::EndCombo();
                    }
                }
                ppChanged |= ImGui::SliderFloat(
                    "GTAO Radius (m)", &pp.gtao.radiusMeters, 0.1F, 4.0F, "%.2f m");
                drawKeyControls("r.gtao.radiusMeters");
                ppChanged |=
                    ImGui::SliderFloat("GTAO Strength", &pp.gtao.strength, 0.0F, 3.0F, "%.2f");
                drawKeyControls("r.gtao.strength");
                ppChanged |=
                    ImGui::SliderFloat("GTAO Falloff", &pp.gtao.falloff, 0.0F, 0.95F, "%.2f");
                drawKeyControls("r.gtao.falloff");
                {
                    constexpr const char* kThicknessModes[] = {
                        "None (Baseline)", "Flower Decay", "XeGTAO Z-Comp"};
                    int modeIdx = static_cast<int>(pp.gtao.thicknessMode);
                    if (ImGui::Combo(
                            "Thin Occluder Mode",
                            &modeIdx,
                            kThicknessModes,
                            IM_ARRAYSIZE(kThicknessModes))) {
                        pp.gtao.thicknessMode = static_cast<render::GtaoThicknessMode>(modeIdx);
                        if (pp.gtao.thicknessMode == render::GtaoThicknessMode::FlowerDecay &&
                            pp.gtao.thicknessHeuristic <= 0.0F) {
                            pp.gtao.thicknessHeuristic = 0.35F;
                        } else if (
                            pp.gtao.thicknessMode ==
                                render::GtaoThicknessMode::XeGtaoCompensation &&
                            pp.gtao.thicknessHeuristic <= 0.0F) {
                            pp.gtao.thicknessHeuristic = 1.0F;
                        }
                        ppChanged = true;
                    }
                    if (pp.gtao.thicknessMode != render::GtaoThicknessMode::None) {
                        const float maxVal =
                            pp.gtao.thicknessMode == render::GtaoThicknessMode::FlowerDecay ? 1.0F
                                                                                            : 4.0F;
                        const char* label =
                            pp.gtao.thicknessMode == render::GtaoThicknessMode::FlowerDecay
                                ? "Horizon Decay"
                                : "XeGTAO Z-Comp";
                        ppChanged |= ImGui::SliderFloat(
                            label, &pp.gtao.thicknessHeuristic, 0.0F, maxVal, "%.2f");
                    }
                    constexpr std::array<std::uint32_t, 3> kRadiusCaps{64u, 128u, 256u};
                    constexpr const char* kRadiusLabels[] = {
                        "64 px (Baseline)", "128 px", "256 px"};
                    int capIdx = pp.gtao.maxScreenRadiusPx >= 256u
                                     ? 2
                                     : (pp.gtao.maxScreenRadiusPx >= 128u ? 1 : 0);
                    if (ImGui::Combo(
                            "Max Search Radius",
                            &capIdx,
                            kRadiusLabels,
                            IM_ARRAYSIZE(kRadiusLabels))) {
                        pp.gtao.maxScreenRadiusPx = kRadiusCaps[static_cast<std::size_t>(capIdx)];
                        ppChanged = true;
                    }
                }
                if (ImGui::TreeNode("Temporal GTAO (AO-05 / AO-06 / TA-10)")) {
                    if (pp.gtao.temporalEnabled) {
                        ImGui::TextDisabled("24-Phase Sampling (required by accumulation)");
                    } else {
                        ppChanged |= ImGui::Checkbox(
                            "24-Phase Temporal Sampling (AO-05)", &pp.gtao.temporalSampling);
                    }
                    if (pp.gtao.usesTemporalSampling()) {
                        ppChanged |=
                            ImGui::Checkbox("Pause AO Phase", &pp.gtao.temporalPhasePaused);
                        bool hasFixedPhase = pp.gtao.fixedTemporalPhase.has_value();
                        if (ImGui::Checkbox("Fixed AO Phase", &hasFixedPhase)) {
                            if (hasFixedPhase) {
                                pp.gtao.fixedTemporalPhase = 0u;
                            } else {
                                pp.gtao.fixedTemporalPhase.reset();
                            }
                            ppChanged = true;
                        }
                        if (pp.gtao.fixedTemporalPhase.has_value()) {
                            if (ImGui::Button("Step AO Phase")) {
                                pp.gtao.fixedTemporalPhase =
                                    (*pp.gtao.fixedTemporalPhase + 1u) % 24u;
                                ppChanged = true;
                            }
                            int fixed = static_cast<int>(*pp.gtao.fixedTemporalPhase);
                            if (ImGui::SliderInt("AO Phase [0..23]", &fixed, 0, 23)) {
                                pp.gtao.fixedTemporalPhase = static_cast<std::uint32_t>(fixed);
                                ppChanged = true;
                            }
                        }
                    }
                    const bool temporalDisabled = !input.gtaoTemporalSupport.supported;
                    if (temporalDisabled) {
                        ImGui::BeginDisabled();
                    }
                    ppChanged |= ImGui::Checkbox(
                        temporalDisabled ? "Temporal Accumulation (Unavailable)"
                                         : "Temporal Accumulation (AO-06)",
                        &pp.gtao.temporalEnabled);
                    if (temporalDisabled) {
                        ImGui::EndDisabled();
                    }
                    if (pp.gtao.temporalEnabled) {
                        ppChanged |=
                            ImGui::Checkbox("Adaptive AO Weight", &pp.gtao.temporalAdaptiveWeight);
                        ppChanged |= ImGui::SliderFloat(
                            "AO History Weight",
                            &pp.gtao.temporalHistoryWeight,
                            0.0F,
                            0.96F,
                            "%.2f");
                        if (pp.gtao.temporalMinHistoryWeight > pp.gtao.temporalHistoryWeight) {
                            pp.gtao.temporalMinHistoryWeight = pp.gtao.temporalHistoryWeight;
                        }
                        ppChanged |= ImGui::SliderFloat(
                            "AO Variance Gamma",
                            &pp.gtao.temporalVarianceGamma,
                            0.25F,
                            4.0F,
                            "%.2f");
                    }
                    ImGui::TreePop();
                }
                {
                    constexpr std::array<const char*, render::kGtaoDebugViewCount> kGtaoDbgLabels{
                        "Off (Lit)",
                        "Raw AO (Before Blur)",
                        "Spatial AO (5x5 Bilateral)",
                        "Temporal AO (Accumulated)",
                        "AO History Weight",
                        "AO Reject Reason"};
                    int dbgIdx = static_cast<int>(pp.gtao.resolvedDebugView());
                    if (ImGui::Combo(
                            "GTAO Debug View",
                            &dbgIdx,
                            kGtaoDbgLabels.data(),
                            static_cast<int>(kGtaoDbgLabels.size()))) {
                        pp.gtao.debugView = static_cast<render::GtaoDebugView>(dbgIdx);
                        pp.gtao.debugVisualize =
                            (pp.gtao.debugView == render::GtaoDebugView::RawAo ||
                             pp.gtao.debugView == render::GtaoDebugView::SpatialAo);
                        pp.gtao.debugRaw = (pp.gtao.debugView == render::GtaoDebugView::RawAo);
                        ppChanged = true;
                    }
                }
            }
            ppChanged |= ImGui::Checkbox("Bloom (HDR Multi-Mip)", &pp.bloom.enabled);
            drawKeyControls("r.bloom.enabled");
            if (pp.bloom.enabled) {
                ppChanged |=
                    ImGui::SliderFloat("Bloom Threshold", &pp.bloom.threshold, 0.0F, 5.0F, "%.2f");
                drawKeyControls("r.bloom.threshold");
                ppChanged |=
                    ImGui::SliderFloat("Bloom Intensity", &pp.bloom.intensity, 0.0F, 2.0F, "%.2f");
                drawKeyControls("r.bloom.intensity");
                ppChanged |= ImGui::SliderFloat("Bloom Knee", &pp.bloom.knee, 0.0F, 1.0F, "%.2f");
                drawKeyControls("r.bloom.knee");
                int mips = static_cast<int>(pp.bloom.mipCount);
                if (ImGui::SliderInt("Bloom Mips", &mips, 1, 8)) {
                    pp.bloom.mipCount = static_cast<std::uint32_t>(mips);
                    ppChanged = true;
                }
                drawKeyControls("r.bloom.mipCount");
            }
            constexpr std::array<const char*, render::kAntiAliasingModeCount> kAaModeLabels{
                "Off", "FXAA (Edge Antialiasing)", "Native TAA (TA-04..08)"};
            int aaModeIdx = static_cast<int>(pp.resolvedAntiAliasingMode());
            if (ImGui::Combo(
                    "Anti-Aliasing",
                    &aaModeIdx,
                    kAaModeLabels.data(),
                    static_cast<int>(kAaModeLabels.size()))) {
                const auto nextMode = static_cast<render::AntiAliasingMode>(aaModeIdx);
                pp.aaMode = nextMode;
                pp.fxaa.enabled = (nextMode == render::AntiAliasingMode::Fxaa);
                ppChanged = true;
            }
            drawKeyControls("r.aa.mode");
            if (pp.usesTaa() && ImGui::TreeNode("Native TAA Controls (TA-04..08)")) {
                constexpr std::array<const char*, 5> kClipLabels{
                    "None (TA-04)",
                    "RGB Clamp (TA-05)",
                    "YCoCg Clamp (TA-05)",
                    "YCoCg AABB Clip (TA-05)",
                    "Variance Clip (TA-06)"};
                int clipIdx = static_cast<int>(pp.taa.clipMode);
                if (ImGui::Combo(
                        "Neighborhood Clip",
                        &clipIdx,
                        kClipLabels.data(),
                        static_cast<int>(kClipLabels.size()))) {
                    pp.taa.clipMode = static_cast<render::TaaClipMode>(clipIdx);
                    ppChanged = true;
                }
                if (pp.taa.clipMode == render::TaaClipMode::VarianceClip) {
                    ppChanged |= ImGui::SliderFloat(
                        "Variance Gamma", &pp.taa.varianceGamma, 0.25F, 4.0F, "%.2f");
                }
                constexpr std::array<const char*, 3> kDilLabels{
                    "Center (TA-04)", "Cross 5-Tap (TA-07)", "Box 3x3 (TA-07)"};
                int dilIdx = static_cast<int>(pp.taa.velocityDilation);
                if (ImGui::Combo(
                        "Velocity Dilation",
                        &dilIdx,
                        kDilLabels.data(),
                        static_cast<int>(kDilLabels.size()))) {
                    pp.taa.velocityDilation = static_cast<render::TaaVelocityDilation>(dilIdx);
                    ppChanged = true;
                }
                constexpr std::array<const char*, 2> kHistFilterLabels{
                    "Bilinear (TA-04)", "Catmull-Rom 5-Tap"};
                int hfIdx = static_cast<int>(pp.taa.historyFilter);
                if (ImGui::Combo(
                        "History Filter",
                        &hfIdx,
                        kHistFilterLabels.data(),
                        static_cast<int>(kHistFilterLabels.size()))) {
                    pp.taa.historyFilter = static_cast<render::TaaHistoryFilter>(hfIdx);
                    ppChanged = true;
                }
                ppChanged |= ImGui::Checkbox("Adaptive Weight (TA-08)", &pp.taa.adaptiveWeight);
                ppChanged |=
                    ImGui::Checkbox("Depth Disocclusion (TA-07)", &pp.taa.depthDisocclusion);
                ppChanged |=
                    ImGui::Checkbox("Sky Rotation Reprojection", &pp.taa.skyRotationReprojection);
                ppChanged |= ImGui::Checkbox("Karis HDR Weighting", &pp.taa.karisWeighting);
                ppChanged |= ImGui::SliderFloat(
                    "Base History Weight", &pp.taa.baseHistoryWeight, 0.0F, 0.98F, "%.2f");
                if (pp.taa.minHistoryWeight > pp.taa.baseHistoryWeight) {
                    pp.taa.minHistoryWeight = pp.taa.baseHistoryWeight;
                }
                ppChanged |= ImGui::SliderFloat(
                    "Reactive Strength", &pp.taa.reactiveStrength, 0.0F, 1.0F, "%.2f");
                constexpr std::array<const char*, render::kTaaDebugViewCount> kTaaDbgLabels{
                    "Off (Resolved)",
                    "Current Reconstructed",
                    "Reprojected History",
                    "History Validity",
                    "Resolved Color",
                    "History Difference x4",
                    "Pre-Clip History",
                    "Post-Clip History",
                    "Clip Magnitude",
                    "Disocclusion Mask",
                    "Dilated Velocity",
                    "Depth Difference",
                    "Reject Reason",
                    "History Weight",
                    "Reactive Mask"};
                int taaDbgIdx = static_cast<int>(pp.taa.debugView);
                if (ImGui::Combo(
                        "TAA Debug View",
                        &taaDbgIdx,
                        kTaaDbgLabels.data(),
                        static_cast<int>(kTaaDbgLabels.size()))) {
                    pp.taa.debugView = static_cast<render::TaaDebugView>(taaDbgIdx);
                    ppChanged = true;
                }
                ImGui::TreePop();
            }
            if (ImGui::TreeNode("Adaptive Sharpen (TA-09 Display Branch)")) {
                constexpr std::array<const char*, render::kSharpenModeCount> kSharpenLabels{
                    "Off (Default)", "Unsharp Mask (Ref)", "AMD CAS", "AMD RCAS"};
                const bool sharpDisabled = !input.sharpenSupport.supported;
                if (sharpDisabled) {
                    ImGui::BeginDisabled();
                }
                int sharpIdx = static_cast<int>(pp.sharpen.mode);
                if (ImGui::Combo(
                        sharpDisabled ? "Sharpen Mode (Unavailable)" : "Sharpen Mode",
                        &sharpIdx,
                        kSharpenLabels.data(),
                        static_cast<int>(kSharpenLabels.size()))) {
                    pp.sharpen.mode = static_cast<render::SharpenMode>(sharpIdx);
                    ppChanged = true;
                }
                if (sharpDisabled) {
                    ImGui::EndDisabled();
                }
                if (pp.sharpen.mode != render::SharpenMode::Off) {
                    ppChanged |= ImGui::SliderFloat(
                        "Sharpen Strength", &pp.sharpen.strength, 0.0F, 1.0F, "%.2f");
                    constexpr std::array<const char*, render::kSharpenDebugViewCount>
                        kSharpDbgLabels{
                            "Off (Sharpened HDR)", "Sharpen Delta x8", "Local Contrast Amp"};
                    int sDbgIdx = static_cast<int>(pp.sharpen.debugView);
                    if (ImGui::Combo(
                            "Sharpen Debug View",
                            &sDbgIdx,
                            kSharpDbgLabels.data(),
                            static_cast<int>(kSharpDbgLabels.size()))) {
                        pp.sharpen.debugView = static_cast<render::SharpenDebugView>(sDbgIdx);
                        ppChanged = true;
                    }
                }
                ImGui::TreePop();
            }
            if (ImGui::TreeNode("Temporal Foundation (TA-01..03)")) {
                constexpr std::array<const char*, render::kTemporalDebugViewCount> kMotionVisLabels{
                    "Off", "Motion Direction", "Motion Magnitude (0..16 px)", "Invalid Motion"};
                int mVis = static_cast<int>(pp.temporal.debugView);
                if (ImGui::Combo(
                        "Motion Debug View",
                        &mVis,
                        kMotionVisLabels.data(),
                        static_cast<int>(kMotionVisLabels.size()))) {
                    pp.temporal.debugView = static_cast<render::TemporalDebugView>(mVis);
                    ppChanged = true;
                }
                ppChanged |= ImGui::Checkbox(
                    "Camera Jitter (Halton 2,3 - Debug)", &pp.temporal.jitterEnabled);
                if (pp.temporal.jitterEnabled) {
                    ppChanged |= ImGui::Checkbox("Pause Jitter", &pp.temporal.jitterPaused);
                    int lockedPhase = pp.temporal.fixedJitterPhase.has_value()
                                          ? static_cast<int>(*pp.temporal.fixedJitterPhase)
                                          : -1;
                    if (ImGui::SliderInt(
                            "Lock Phase (-1 Auto)",
                            &lockedPhase,
                            -1,
                            static_cast<int>(pp.temporal.jitterPeriod) - 1)) {
                        if (lockedPhase < 0) {
                            pp.temporal.fixedJitterPhase.reset();
                        } else {
                            pp.temporal.fixedJitterPhase = static_cast<std::uint32_t>(lockedPhase);
                        }
                        ppChanged = true;
                    }
                }
                ImGui::TreePop();
            }
            if (ImGui::TreeNode("Shader Lab (Experiment Params)")) {
                ppChanged |= ImGui::Checkbox("Enable Shader Lab", &pp.shaderLab.enabled);
                ImGui::SameLine();
                if (ImGui::SmallButton("Reset##slab")) {
                    pp.shaderLab.values = {0.5F, 1.5F, 0.15F, 0.65F, 0.0F, 0.0F, 0.0F, 0.0F};
                    ppChanged = true;
                }
                constexpr std::array<const char*, 8> kLabLabels{
                    "P0 Threshold",
                    "P1 Bright Gain",
                    "P2 Dim Scale",
                    "P3 Tint Mix",
                    "P4",
                    "P5",
                    "P6",
                    "P7"};
                for (std::size_t i = 0u; i < pp.shaderLab.values.size(); ++i) {
                    ppChanged |= ImGui::DragFloat(kLabLabels[i], &pp.shaderLab.values[i], 0.02F);
                }
                ImGui::TreePop();
            }
            if (ppChanged) {
                actions.requestedPostProcess = pp;
            }
        }

        if (ImGui::CollapsingHeader("Transparency", ImGuiTreeNodeFlags_DefaultOpen)) {
            const auto currentTrans = input.activeTransparencyMode;
            if (ImGui::RadioButton(
                    "Sorted Alpha (Default)",
                    currentTrans == render::TransparencyMode::SortedAlpha)) {
                if (currentTrans != render::TransparencyMode::SortedAlpha) {
                    actions.requestedTransparencyMode = render::TransparencyMode::SortedAlpha;
                }
            }
            const bool oitDisabled = !input.oitSupport.supported;
            if (oitDisabled) {
                ImGui::BeginDisabled();
            }
            if (ImGui::RadioButton(
                    "Weighted Blended OIT",
                    currentTrans == render::TransparencyMode::WeightedBlendedOIT)) {
                if (currentTrans != render::TransparencyMode::WeightedBlendedOIT) {
                    actions.requestedTransparencyMode =
                        render::TransparencyMode::WeightedBlendedOIT;
                }
            }
            if (oitDisabled) {
                ImGui::EndDisabled();
                const std::string safeReason = sanitizeDisplayUtf8(
                    input.oitSupport.reason.empty() ? "Device lacks OIT capability"
                                                    : input.oitSupport.reason,
                    160u);
                ImGui::TextColored(
                    ImVec4(0.95F, 0.72F, 0.35F, 1.0F), "OIT Unavailable: %s", safeReason.c_str());
            } else if (
                currentTrans == render::TransparencyMode::WeightedBlendedOIT &&
                input.viewport.available && input.viewport.width > 0u &&
                input.viewport.height > 0u) {
                const double transientKiB = static_cast<double>(input.viewport.width) *
                                            static_cast<double>(input.viewport.height) * 10.0 /
                                            1024.0;
                ImGui::TextDisabled(
                    "OIT Transient Attachments: %.1f KiB (RGBA16F + R16F)", transientKiB);
            }
        }

        ImGui::SeparatorText("Debug View (8 Channels)");
        constexpr std::array<const char*, runtime::kDebugViewModeCount> kViewLabels{
            "Final (ACES HDR)",
            "BaseColor (Albedo)",
            "View Normal",
            "Metallic / Roughness",
            "Main Depth (Reverse-Z)",
            "Shadow Depth (1:1)",
            "Emissive (ACES HDR)",
            "Ambient Occlusion",
        };
        const bool shadowViewAvailable =
            input.shadowsSupported && input.activeLight.castShadows &&
            input.activeShadowSettings.mode != render::DirectionalShadowMode::Off;
        const int currentMode = static_cast<int>(input.activeViewMode);
        for (int i = 0; i < static_cast<int>(kViewLabels.size()); ++i) {
            const bool isShadowView = (i == static_cast<int>(runtime::DebugViewMode::ShadowDepth));
            const bool disabled = isShadowView && !shadowViewAvailable;
            if (disabled) {
                ImGui::BeginDisabled();
            }
            const char* label =
                disabled ? "Shadow Depth (Unavailable: Shadows Off)" : kViewLabels[i];
            if (ImGui::RadioButton(label, currentMode == i)) {
                actions.requestedViewMode = static_cast<runtime::DebugViewMode>(i);
            }
            if (disabled) {
                ImGui::EndDisabled();
            }
        }

        ImGui::SeparatorText("Exposure & Directional Light");
        float exposure = input.activeExposureEV;
        if (ImGui::SliderFloat("Exposure (EV)", &exposure, -4.0F, 4.0F, "%.2f")) {
            actions.requestedExposureEV = exposure;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("0")) {
            actions.requestedExposureEV = 0.F;
        }

        const render::DirectionalLight currentLight = input.activeLight;
        render::DirectionalLight light = currentLight;
        bool lightChanged = false;
        bool lightSingleStep = false;
        bool lightDeactivated = false;
        const char* lightPropKey = "directional_light";
        std::string lightPropLabel = "Edit Directional Light";

        if (input.shadowsSupported) {
            if (ImGui::Checkbox("Cast Directional Shadows", &light.castShadows)) {
                lightChanged = true;
                lightSingleStep = true;
                lightPropLabel = "Toggle Directional Shadows";
            }
        } else {
            ImGui::TextDisabled("Directional Shadows: Disabled at startup");
        }
        if (ImGui::SliderFloat("Intensity", &light.intensity, 0.0F, 12.0F, "%.2f")) {
            lightChanged = true;
            lightPropKey = "intensity";
            lightPropLabel = "Directional Light Intensity";
        }
        lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

        float azimuth = 0.F;
        float elevation = 0.F;
        directionToAngles(light.direction, azimuth, elevation);
        bool anglesChanged = false;
        if (ImGui::SliderFloat("Light Azimuth", &azimuth, -180.F, 180.F, "%.1f deg")) {
            anglesChanged = true;
            lightPropKey = "direction";
            lightPropLabel = "Directional Light Direction";
        }
        lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
        if (ImGui::SliderFloat("Light Elevation", &elevation, 8.F, 88.F, "%.1f deg")) {
            anglesChanged = true;
            lightPropKey = "direction";
            lightPropLabel = "Directional Light Direction";
        }
        lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();
        if (anglesChanged) {
            light.direction = anglesToDirection(azimuth, elevation);
            lightChanged = true;
        }
        if (ImGui::ColorEdit3("Light Color", light.color.data())) {
            lightChanged = true;
            lightPropKey = "color";
            lightPropLabel = "Directional Light Color";
        }
        lightDeactivated |= ImGui::IsItemDeactivatedAfterEdit();

        if (lightChanged) {
            if (input.outline != nullptr) {
                const std::uint64_t sceneGeneration = input.outline->sceneGeneration;
                if (lightSingleStep) {
                    ctx.commands.requestCommitPreview();
                    m_hasDragInitialLight = false;
                    m_dragInitialLightOverride.reset();
                    m_activeLightPreviewKey.clear();
                    ctx.commands.enqueue(
                        std::make_unique<DirectionalLightEditCmd>(
                            sceneGeneration,
                            input.activeSceneLightOverride,
                            std::optional<render::DirectionalLight>(light),
                            std::move(lightPropLabel)));
                } else {
                    const std::string key = std::string("dir_light_") + lightPropKey;
                    if (!ctx.commands.hasActivePreview() || !m_hasDragInitialLight ||
                        m_activeLightPreviewKey != key) {
                        m_activeLightPreviewKey = key;
                        m_hasDragInitialLight = true;
                        m_dragInitialLightOverride = input.activeSceneLightOverride;
                    }
                    ctx.commands.updatePreview(makeDirectionalLightPreview(
                        sceneGeneration,
                        m_dragInitialLightOverride,
                        light,
                        key,
                        std::move(lightPropLabel)));
                }
            } else {
                actions.requestedLight = light;
            }
        }
        if (lightDeactivated && ctx.commands.hasActivePreview()) {
            ctx.commands.requestCommitPreview();
            m_hasDragInitialLight = false;
            m_dragInitialLightOverride.reset();
            m_activeLightPreviewKey.clear();
        } else if (!ctx.commands.hasActivePreview() && m_hasDragInitialLight) {
            m_hasDragInitialLight = false;
            m_dragInitialLightOverride.reset();
            m_activeLightPreviewKey.clear();
        }

        if (ImGui::CollapsingHeader("Directional Shadows (CSM)", ImGuiTreeNodeFlags_DefaultOpen)) {
            render::DirectionalShadowSettings sh = input.activeShadowSettings;
            bool shChanged = false;
            constexpr std::array<const char*, render::kDirectionalShadowModeCount> kShadowModes{
                "Off", "Single (1-Layer)", "4-Cascade CSM"};
            int shModeIdx = static_cast<int>(sh.mode);
            if (ImGui::Combo(
                    "Shadow Mode",
                    &shModeIdx,
                    kShadowModes.data(),
                    static_cast<int>(kShadowModes.size()))) {
                sh.mode = static_cast<render::DirectionalShadowMode>(shModeIdx);
                shChanged = true;
            }
            drawKeyControls("r.shadow.mode");

            if (sh.mode != render::DirectionalShadowMode::Off) {
                constexpr std::array<std::uint32_t, 4u> kResOptions{512u, 1024u, 2048u, 4096u};
                constexpr std::array<const char*, 4u> kResLabels{
                    "512 x 512", "1024 x 1024", "2048 x 2048", "4096 x 4096"};
                int resIdx = 2;
                for (int i = 0; i < 4; ++i) {
                    if (kResOptions[static_cast<std::size_t>(i)] == sh.resolution) {
                        resIdx = i;
                        break;
                    }
                }
                if (ImGui::Combo(
                        "Shadow Resolution",
                        &resIdx,
                        kResLabels.data(),
                        static_cast<int>(kResLabels.size()))) {
                    sh.resolution = kResOptions[static_cast<std::size_t>(resIdx)];
                    shChanged = true;
                }
                drawKeyControls("r.shadow.resolution");

                if (sh.mode == render::DirectionalShadowMode::Csm) {
                    shChanged |= ImGui::SliderFloat(
                        "Shadow Distance (m)", &sh.maxDistance, 10.0F, 500.0F, "%.1f m");
                    drawKeyControls("r.shadow.distance");
                    shChanged |=
                        ImGui::SliderFloat("Split Lambda", &sh.splitLambda, 0.0F, 1.0F, "%.2f");
                    drawKeyControls("r.shadow.splitLambda");
                    shChanged |= ImGui::SliderFloat(
                        "Cascade Blend", &sh.cascadeBlendFraction, 0.0F, 0.40F, "%.2f");
                    drawKeyControls("r.shadow.cascadeBlend");
                    shChanged |=
                        ImGui::SliderFloat("Far Fade", &sh.farFadeFraction, 0.0F, 0.40F, "%.2f");
                    shChanged |= ImGui::SliderFloat(
                        "Normal Bias (texels)", &sh.csmNormalBiasTexels, 0.0F, 8.0F, "%.2f");
                    drawKeyControls("r.shadow.normalBias");
                } else {
                    shChanged |= ImGui::SliderFloat(
                        "Single Normal Bias (m)", &sh.normalBias, 0.0F, 0.25F, "%.4f m");
                }

                shChanged |= ImGui::SliderFloat("Depth Bias", &sh.depthBias, 0.0F, 0.01F, "%.5f");
                drawKeyControls("r.shadow.depthBias");
                shChanged |= ImGui::SliderFloat(
                    "PCF Radius (texels)", &sh.pcfRadiusTexels, 0.0F, 4.0F, "%.2f");
                drawKeyControls("r.shadow.pcfRadius");

                if (sh.mode == render::DirectionalShadowMode::Csm) {
                    shChanged |=
                        ImGui::Checkbox("Visualize Cascades (Tint)", &sh.visualizeCascades);
                    shChanged |= ImGui::Checkbox("Freeze Shadow Frustum", &sh.freezeFrustum);
                    constexpr std::array<const char*, 4u> kLayerLabels{
                        "Cascade 0 (Near)", "Cascade 1", "Cascade 2", "Cascade 3 (Far)"};
                    int layerIdx = static_cast<int>(sh.debugLayer < 4u ? sh.debugLayer : 0u);
                    if (ImGui::Combo(
                            "ShadowDepth Layer",
                            &layerIdx,
                            kLayerLabels.data(),
                            static_cast<int>(kLayerLabels.size()))) {
                        sh.debugLayer = static_cast<std::uint32_t>(layerIdx);
                        shChanged = true;
                    }
                }

                const std::uint32_t layers =
                    (sh.mode == render::DirectionalShadowMode::Csm) ? sh.cascadeCount : 1u;
                const double shadowVramMiB = static_cast<double>(sh.resolution) *
                                             static_cast<double>(sh.resolution) * 4.0 *
                                             static_cast<double>(layers) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "Shadow Map VRAM: %.2f MiB (%ux%u x %u D32F)",
                    shadowVramMiB,
                    sh.resolution,
                    sh.resolution,
                    layers);
                if (input.gpuTimings.shadowMs) {
                    ImGui::TextDisabled("Shadow GPU Total: %.3f ms", *input.gpuTimings.shadowMs);
                    if (sh.mode == render::DirectionalShadowMode::Csm) {
                        for (std::uint32_t ci = 0u; ci < 4u; ++ci) {
                            const auto& cCull = input.gpuTimings.shadowCascadeCullMs[ci];
                            const auto& cDraw = input.gpuTimings.shadowCascadeDrawMs[ci];
                            if (cCull || cDraw) {
                                ImGui::TextDisabled(
                                    "  C%u: cull %.3f ms | draw %.3f ms",
                                    ci,
                                    cCull.value_or(0.0),
                                    cDraw.value_or(0.0));
                            }
                        }
                    }
                }
            } else {
                ImGui::TextDisabled("Shadow Map VRAM: 0.00 MiB (pruned)");
            }
            if (shChanged) {
                actions.requestedShadowSettings = sh;
            }
        }

        ImGui::SeparatorText("Camera & Preset");
        ImGui::Text(
            "Camera: (%.2f, %.2f, %.2f)",
            input.activeCamera.position[0],
            input.activeCamera.position[1],
            input.activeCamera.position[2]);
        if (ImGui::Button("Reset Camera")) {
            actions.requestResetCamera = true;
        }
        ImGui::TextDisabled("RMB in Scene View: Roam | WASD/QE | F11: Pure Viewport");

        ImGui::InputText("Preset File", ctx.presetFilenameBuf.data(), ctx.presetFilenameBuf.size());
        const std::filesystem::path presetPath =
            input.presetDirectory / std::filesystem::path(ctx.presetFilenameBuf.data());
        if (ImGui::Button("Save Preset")) {
            actions.requestSavePreset = presetPath;
        }
        ImGui::SameLine();
        if (ImGui::Button("Load Preset")) {
            actions.requestLoadPreset = presetPath;
        }
        if (!ctx.statusMessage.empty()) {
            const ImVec4 color =
                ctx.statusOk ? ImVec4(0.45F, 0.92F, 0.55F, 1.F) : ImVec4(0.96F, 0.42F, 0.42F, 1.F);
            ImGui::TextColored(color, "%s", ctx.statusMessage.c_str());
        }
    }
    ImGui::End();
}

} // namespace ar::app
