#pragma once
#include "editor/AppPaths.h"
#include "editor/core/DocumentService.h"
#include "editor/core/EditorFrameTypes.h"
#include "core/Error.h"
#include "render/FreeCameraController.h"

namespace ar::runtime {
class RuntimeSession;
}

namespace ar::app {
class EditorShell;
// Owns the ordered application lifecycle; UI and scene mutation remain separate stages.
class EditorApp {
public:
    int run(const LaunchOptions& options, const AppPaths& paths, bool hasExplicitSceneArg);

private:
    std::expected<bool, core::Error> processActions(
        runtime::RuntimeSession& session,
        EditorShell& shell,
        render::FreeCameraController& camera,
        const EditorFrameActions& actions,
        const DocumentService& document,
        const std::filesystem::path& assetRoot,
        const std::filesystem::path& bundledPresets,
        const std::string& sceneRef,
        const std::optional<render::StaticCamera>& initialSceneCamera);
};
} // namespace ar::app
