#include "editor/ui/settings/SettingsCommon.h"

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

void drawLightingSettingsPage(
    EditorPanelContext& ctx,
    const EditorFrameInput& input,
    EditorFrameActions& actions,
    LightingPageState& state) {
    ImGui::PushID("settings_sun_sky");

    ImGui::SeparatorText("Directional Sun Light");
    ImGui::TextDisabled("Edits persist in the scene file (Ctrl+S) and support Undo / Redo.");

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
                state.hasDragInitialLight = false;
                state.dragInitialLightOverride.reset();
                state.activeLightPreviewKey.clear();
                ctx.commands.enqueue(
                    std::make_unique<DirectionalLightEditCmd>(
                        sceneGeneration,
                        input.activeSceneLightOverride,
                        std::optional<render::DirectionalLight>(light),
                        std::move(lightPropLabel)));
            } else {
                const std::string key = std::string("dir_light_") + lightPropKey;
                if (!ctx.commands.hasActivePreview() || !state.hasDragInitialLight ||
                    state.activeLightPreviewKey != key) {
                    state.activeLightPreviewKey = key;
                    state.hasDragInitialLight = true;
                    state.dragInitialLightOverride = input.activeSceneLightOverride;
                }
                ctx.commands.updatePreview(makeDirectionalLightPreview(
                    sceneGeneration,
                    state.dragInitialLightOverride,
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
        state.hasDragInitialLight = false;
        state.dragInitialLightOverride.reset();
        state.activeLightPreviewKey.clear();
    } else if (!ctx.commands.hasActivePreview() && state.hasDragInitialLight) {
        state.hasDragInitialLight = false;
        state.dragInitialLightOverride.reset();
        state.activeLightPreviewKey.clear();
    }

    ImGui::SeparatorText("Sky & Environment (IBL)");
    if (!state.hdrPathInitialized && !input.defaultHdrPath.empty()) {
        const std::string defUtf8 = pathToUtf8(input.defaultHdrPath);
        std::snprintf(state.hdrPathBuf.data(), state.hdrPathBuf.size(), "%s", defUtf8.c_str());
        state.hdrPathInitialized = true;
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
        "Status: %s (%s)",
        stateLabel,
        env.sourceLabel.empty() ? "default" : env.sourceLabel.c_str());
    if (env.sourceWidth > 0u && env.sourceHeight > 0u) {
        ImGui::TextDisabled(
            "HDR %ux%u%s | Decode %.1f ms | Bake %.1f ms | Publish %.1f ms",
            env.sourceWidth,
            env.sourceHeight,
            env.downscaled ? " [Downscaled]" : "",
            env.lastDecodeMs,
            env.lastBakeMs,
            env.lastPublishMs);
    } else if (env.lastBakeMs > 0.0 || env.lastPublishMs > 0.0) {
        ImGui::TextDisabled("Bake %.1f ms | Publish %.1f ms", env.lastBakeMs, env.lastPublishMs);
    }
    if (env.state == runtime::EnvironmentLoadState::Failed && !env.errorMessage.empty()) {
        const std::string safeErr = sanitizeDisplayUtf8(env.errorMessage, 160u);
        ImGui::TextColored(
            ImVec4(0.96F, 0.42F, 0.42F, 1.F),
            "Environment Error [%s]: %s",
            env.errorStage.c_str(),
            safeErr.c_str());
    }

    const auto curSky = [&]() -> const runtime::SkySettings& {
        return currentSkySettings(input, actions);
    };
    const auto editSky = [&]() -> runtime::SkySettings& { return ensureSkyEdit(input, actions); };

    bool renderSkybox = curSky().renderSkybox;
    if (ImGui::Checkbox("Render Skybox", &renderSkybox)) {
        editSky().renderSkybox = renderSkybox;
    }
    float skyIntensity = curSky().intensity;
    if (ImGui::SliderFloat("Sky Intensity", &skyIntensity, 0.F, 8.F, "%.2f")) {
        editSky().intensity = skyIntensity;
    }
    float skyDeg = curSky().rotationRadians * kRadToDeg;
    if (ImGui::SliderFloat("Sky Rotation", &skyDeg, -180.F, 180.F, "%.1f deg")) {
        editSky().rotationRadians = skyDeg * kDegToRad;
    }

    ImGui::InputText("HDR Path", state.hdrPathBuf.data(), state.hdrPathBuf.size());
    if (ImGui::Button("Load HDR")) {
        runtime::EnvironmentRequest req{};
        req.kind = runtime::EnvironmentSourceKind::HdrFile;
        req.hdrPath = std::filesystem::path(state.hdrPathBuf.data());
#ifdef NDEBUG
        req.bakeSettings.skyboxExtent = 1024u;
        req.bakeSettings.maxBakeBytes = 128u * 1024u * 1024u;
#else
        req.bakeSettings.skyboxExtent = 512u;
#endif
        runtime::SkySettings nextSky = curSky();
        nextSky.renderSkybox = true;
        req.applySkySettings = nextSky;
        actions.requestedEnvironment = std::move(req);
    }
    ImGui::SameLine();
    if (ImGui::Button("Neutral Sky")) {
        runtime::EnvironmentRequest req{};
        req.kind = runtime::EnvironmentSourceKind::Preset;
        req.preset = render::EnvironmentPreset::Constant;
        runtime::SkySettings nextSky = curSky();
        nextSky.renderSkybox = true;
        req.applySkySettings = nextSky;
        actions.requestedEnvironment = std::move(req);
    }

    ImGui::SeparatorText("Pipeline & GPU Timing");
    drawPipelineStageRow(
        "Deferred Lighting", true, input.gpuTimings.lightingMs, input.gpuTimings.available);
    drawPipelineStageRow(
        "Skybox",
        curSky().renderSkybox,
        input.gpuTimings.skyboxMs,
        input.gpuTimings.available,
        "sky hidden");
    ImGui::TextDisabled("Point and Spot lights are edited in the object Inspector.");

    ImGui::PopID();
}

} // namespace ar::app
