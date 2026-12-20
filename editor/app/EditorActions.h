#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

#include "core/Error.h"
#include "render/scene/StaticRenderInput.h"

namespace ar::runtime {
class RuntimeSession;
}
namespace ar::render {
class FreeCameraController;
}

namespace ar::app {

class DocumentService;
struct EditorFrameActions;
class EditorShell;
class RenderConfigStore;

enum class EditorActionOutcome : std::uint8_t {
    Continue = 0u,
    ExitRequested = 1u,
};

// Startup-fixed paths and scene defaults consumed by editor actions.
struct EditorActionEnvironment {
    std::filesystem::path assetRoot;
    std::filesystem::path bundledPresets;
    std::string sceneRef;
    std::optional<render::StaticCamera> initialSceneCamera;
};

struct EditorActionContext {
    runtime::RuntimeSession& runtime;
    EditorShell& shell;
    const DocumentService& document;
    RenderConfigStore& settings;
    render::FreeCameraController& camera;
    const EditorActionEnvironment& environment;
};

// Executes one frame's UI-produced editor actions against runtime, shell, document, render config,
// and camera in a fixed transaction order.
[[nodiscard]] std::expected<EditorActionOutcome, core::Error>
processEditorActions(EditorActionContext context, const EditorFrameActions& actions);

} // namespace ar::app
