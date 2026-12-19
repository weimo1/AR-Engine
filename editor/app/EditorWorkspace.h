#pragma once
#include "editor/AppPaths.h"
#include "editor/EditorShell.h"
#include "render/scene/FreeCameraController.h"
#include "runtime/RuntimeSession.h"

namespace ar::app {
// Application-owned interactive state; headless launches keep these owners empty.
struct EditorWorkspace {
    std::unique_ptr<EditorShell> shell;
    std::optional<render::FreeCameraController> camera;
    std::optional<render::StaticCamera> initialCamera;
    platform::CursorMode cursorMode = platform::CursorMode::Normal;
    static std::expected<EditorWorkspace, core::Error> create(
        runtime::RuntimeSession& session,
        bool interactive,
        const std::filesystem::path& output,
        StartupDisplayMode mode);
    void afterPresent(
        runtime::IViewportResources& session,
        const std::optional<runtime::ViewportRequest>& nextViewportRequest);
    void close(runtime::RuntimeSession& session);
};
} // namespace ar::app
