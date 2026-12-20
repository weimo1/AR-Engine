#pragma once

#include "editor/AppPaths.h"
#include "editor/app/config/RenderConfig.h"
#include "render/lighting/EnvironmentLighting.h"
#include "runtime/RuntimeConfig.h"

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace ar::app {

enum class SceneSelectionSource : std::uint8_t {
    ExplicitCli = 0u,
    DefaultShowcase = 1u,
    DefaultShowroom = 2u,
};

// Owned startup plan resolved strictly from CLI options, app paths, and disk availability.
// Resolving never creates a window, starts background workers, or writes user settings.
struct ResolvedEditorStartup {
    StartupDisplayMode displayMode = StartupDisplayMode::EditorWorkbench;
    bool interactive = true;
    SceneSelectionSource sceneSource = SceneSelectionSource::DefaultShowroom;
    bool hasShowcaseSky = false;
    std::uint32_t shadowResolution = 2048u;
    std::filesystem::path sceneFile;
    std::filesystem::path assetDir;
    std::filesystem::path shaderDir;
    std::filesystem::path outputDir;
    std::filesystem::path showcaseSkyHdr;
    std::string sceneRef;
    render::EnvironmentPreset initialEnvironmentPreset = render::EnvironmentPreset::Directional;
    RenderConfigBaseline renderConfigBaseline = RenderConfigBaseline::Standard;
    runtime::RuntimeConfig runtime;
};

[[nodiscard]] std::expected<ResolvedEditorStartup, std::string> resolveEditorStartup(
    const LaunchOptions& options,
    const AppPaths& paths,
    bool hasExplicitSceneArg,
    std::string runId);

} // namespace ar::app
