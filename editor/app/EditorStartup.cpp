#include "editor/app/EditorStartup.h"

#include <system_error>
#include <utility>

namespace ar::app {
namespace {

constexpr std::uint32_t kDefaultShadowResolution = 2048u;

std::string
sceneReferenceFor(const std::filesystem::path& sceneFile, const std::filesystem::path& contentDir) {
    std::error_code error;
    const auto relative = std::filesystem::relative(sceneFile, contentDir, error);
    if (!error && !relative.empty()) {
        const auto generic = relative.generic_u8string();
        std::string text(generic.begin(), generic.end());
        if (!text.starts_with("..")) {
            return text;
        }
    }
    const auto filename = sceneFile.filename().generic_u8string();
    return std::string(filename.begin(), filename.end());
}

} // namespace

std::expected<ResolvedEditorStartup, std::string> resolveEditorStartup(
    const LaunchOptions& options,
    const AppPaths& paths,
    bool hasExplicitSceneArg,
    std::string runId) {
    ResolvedEditorStartup resolved{};
    resolved.displayMode = resolveStartupDisplayMode(options);
    resolved.interactive = (resolved.displayMode != StartupDisplayMode::DirectAutomated);
    resolved.shadowResolution = kDefaultShadowResolution;

    std::filesystem::path selectedScene = options.scene;
    std::filesystem::path selectedAssetRoot = options.assetRoot;
    resolved.sceneSource = hasExplicitSceneArg ? SceneSelectionSource::ExplicitCli
                                               : SceneSelectionSource::DefaultShowroom;
    if (resolved.interactive && !hasExplicitSceneArg) {
        const std::filesystem::path showcaseScene = paths.content / "showcase" / "scene.json";
        const std::filesystem::path showcaseAssets = paths.content / "showcase" / "assets";
        std::error_code scErr;
        if (std::filesystem::is_regular_file(showcaseScene, scErr) && !scErr &&
            std::filesystem::is_directory(showcaseAssets, scErr) && !scErr) {
            selectedScene = showcaseScene;
            selectedAssetRoot = showcaseAssets;
            resolved.sceneSource = SceneSelectionSource::DefaultShowcase;
        }
    }

    const auto sceneFile = requireReadableFile(selectedScene, "scene file");
    if (!sceneFile) {
        return std::unexpected(sceneFile.error());
    }
    const auto assetDir = requireReadableDirectory(selectedAssetRoot, "asset root");
    if (!assetDir) {
        return std::unexpected(assetDir.error());
    }
    const auto shaderDir = requireReadableDirectory(paths.shaders, "shader directory");
    if (!shaderDir) {
        return std::unexpected(shaderDir.error());
    }
    const auto writableOutput = verifyWritableDirectory(options.output, "output directory");
    if (!writableOutput) {
        return std::unexpected(writableOutput.error());
    }

    resolved.sceneFile = *sceneFile;
    resolved.assetDir = *assetDir;
    resolved.shaderDir = *shaderDir;
    resolved.outputDir = *writableOutput;
    resolved.sceneRef = sceneReferenceFor(*sceneFile, paths.content);

    resolved.showcaseSkyHdr = *assetDir / "sky_lake_mountains.hdr";
    std::error_code skyProbeErr;
    // Feature Test & Occlusion Stress share showcase meshes but use neutral benchmark lighting.
    const bool neutralShowcase = resolved.sceneRef == "showcase/feature_test.json" ||
                                 resolved.sceneRef == "showcase/occlusion_test.json";
    resolved.hasShowcaseSky =
        resolved.interactive && !neutralShowcase &&
        std::filesystem::is_regular_file(resolved.showcaseSkyHdr, skyProbeErr) && !skyProbeErr;

    const bool isDemo = sceneFile->parent_path().parent_path() == paths.content / "demos";
    resolved.initialEnvironmentPreset = (resolved.hasShowcaseSky || isDemo || neutralShowcase)
                                            ? render::EnvironmentPreset::Constant
                                            : render::EnvironmentPreset::Directional;
    resolved.renderConfigBaseline =
        resolved.hasShowcaseSky ? RenderConfigBaseline::Showcase : RenderConfigBaseline::Standard;

    runtime::ProductWindowRuntimeOptions rtOpts{};
    rtOpts.descriptorHeap = options.descriptorHeap;
    rtOpts.visible = options.visible;
    rtOpts.windowTitle = "AR Engine";
    rtOpts.enableScreenshot = options.screenshot.has_value() || options.gbufferProbes.has_value();
    rtOpts.shadowResolution = resolved.shadowResolution;
    rtOpts.initialExposureEV = 0.F;
    rtOpts.staticAssetRoot = resolved.assetDir;
    rtOpts.shaderDirectory = resolved.shaderDir;
    rtOpts.diagnosticsOutputRoot = options.output;
    rtOpts.diagnosticsRunId = std::move(runId);
    resolved.runtime = runtime::RuntimeConfig::forProductWindow(rtOpts);
    return resolved;
}

} // namespace ar::app
