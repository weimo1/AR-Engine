#pragma once
#include "core/Error.h"
#include "editor/AppPaths.h"
#include "editor/app/config/RenderConfig.h"
#include "editor/core/DocumentService.h"
#include "editor/core/EditorFrameTypes.h"
#include "render/scene/FreeCameraController.h"
#include "runtime/PresentationTypes.h"

#include <chrono>
#include <expected>
#include <filesystem>
#include <optional>
#include <string>

namespace ar::runtime {
enum class FrameStatus;
class RuntimeSession;
} // namespace ar::runtime

namespace ar::app {
class EditorShell;
struct EditorWorkspace;

enum class StepDisposition {
    Continue,
    ExitRequested,
};

struct StepOutcome {
    StepDisposition disposition = StepDisposition::Continue;
    std::optional<runtime::FrameStatus> presentStatus{};
};

// Owns the ordered application lifecycle; UI and scene mutation remain separate stages.
class EditorApp {
public:
    int run(const LaunchOptions& options, const AppPaths& paths, bool hasExplicitSceneArg);

    [[nodiscard]] static std::expected<bool, core::Error> processActions(
        runtime::RuntimeSession& session,
        EditorShell& shell,
        RenderConfigStore& renderConfig,
        render::FreeCameraController& camera,
        const EditorFrameActions& actions,
        const DocumentService& document,
        const std::filesystem::path& assetRoot,
        const std::filesystem::path& bundledPresets,
        const std::string& sceneRef,
        const std::optional<render::StaticCamera>& initialSceneCamera);

private:
    int runScene(
        const LaunchOptions& options,
        const AppPaths& paths,
        bool explicitScene,
        std::optional<std::filesystem::path>& next,
        bool& started);
    struct FrameLoopConfig {
        const LaunchOptions& options;
        const AppPaths& paths;
        const DocumentService& document;
        const std::filesystem::path& assetDir;
        const std::filesystem::path& presetDir;
        const std::string& sceneRef;
        bool interactive = false;
        bool hasShowcaseSky = false;
    };

    struct FrameLoopState {
        std::optional<std::filesystem::path> next;
        std::chrono::steady_clock::time_point lastFrameTime = std::chrono::steady_clock::now();
        double lastCpuFrameMs = 0.0;
        unsigned long long tickCount = 0u;
        unsigned long long presentedFrames = 0u;
    };

    struct InteractiveStageResult {
        StepDisposition disposition = StepDisposition::Continue;
        bool inputPolled = false;
        std::optional<runtime::OverlayDrawList> overlay;
        std::optional<runtime::ViewportRequest> nextViewport;
    };

    [[nodiscard]] std::expected<StepOutcome, core::Error> tickFrame(
        runtime::RuntimeSession& session,
        EditorWorkspace& workspace,
        RenderConfigStore& renderConfig,
        const FrameLoopConfig& config,
        FrameLoopState& state,
        runtime::FrameScreenshot& screenshot);

    [[nodiscard]] std::expected<InteractiveStageResult, core::Error> stepInteractiveStage(
        runtime::RuntimeSession& session,
        EditorWorkspace& workspace,
        RenderConfigStore& renderConfig,
        const FrameLoopConfig& config,
        FrameLoopState& state,
        float deltaSeconds,
        bool capture);

    [[nodiscard]] std::expected<StepOutcome, core::Error> presentFrameStep(
        runtime::RuntimeSession& session,
        EditorWorkspace& workspace,
        FrameLoopState& state,
        std::chrono::steady_clock::time_point frameStart,
        bool capture,
        runtime::FrameScreenshot& screenshot,
        const InteractiveStageResult& interactive);
};
} // namespace ar::app
