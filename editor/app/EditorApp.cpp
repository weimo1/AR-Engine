#include "runtime/PresentationTypes.h"
#include "editor/AppPaths.h"
#include "editor/app/EditorApp.h"
#include "editor/app/EditorActions.h"
#include "editor/app/EditorStartup.h"
#include "editor/app/EditorWorkspace.h"
#include "editor/BenchmarkRun.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Profile.h"
#include "editor/AssetFileImport.h"
#include "editor/EditorShell.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentLighting.h"
#include "render/scene/FreeCameraController.h"
#include "runtime/ObservationSettings.h"
#include "runtime/RuntimeSession.h"

#include <algorithm>
#include <array>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#define STBI_WRITE_NO_STDIO
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

namespace {

bool writeGBufferProbes(
    const std::filesystem::path& path, const ar::runtime::FrameScreenshot& frame) {
    constexpr std::array names{"overlap", "far-only", "background"};
    if (frame.gbuffer.size() != names.size()) {
        return false;
    }
    std::ofstream out(path, std::ios::binary);
    out.precision(9);
    const auto array = [&](const auto& values) {
        out << '[';
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i) {
                out << ',';
            }
            out << values[i];
        }
        out << ']';
    };
    out << "{\"extent\":";
    array(std::array{frame.width, frame.height});
    if (frame.indirect) {
        out << ",\"culling\":{\"visible\":" << frame.indirect->visible << ",\"drawn_ids\":";
        array(frame.indirect->drawnIds);
        out << '}';
    }
    out << ",\"probes\":[";
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i) {
            out << ',';
        }
        const auto& probe = frame.gbuffer[i];
        out << "{\"name\":\"" << names[i] << "\",\"pixel\":";
        array(probe.pixel);
        out << ",\"depth\":" << probe.depth << ",\"base_color\":";
        array(probe.baseColor);
        out << ",\"view_normal\":";
        array(probe.normal);
        out << ",\"metallic_roughness\":";
        array(probe.material);
        out << ",\"view_position\":";
        array(probe.viewPosition);
        out << ",\"emissive\":";
        array(probe.emissive);
        out << ",\"ambient_occlusion\":" << probe.ambientOcclusion;
        if (probe.hdrColor) {
            out << ",\"hdr_color\":";
            array(*probe.hdrColor);
            out << ",\"sdr_rgb\":";
            const auto offset =
                (static_cast<std::size_t>(probe.pixel[1]) * frame.width + probe.pixel[0]) * 4;
            array(
                std::array{
                    static_cast<unsigned>(frame.rgba[offset]),
                    static_cast<unsigned>(frame.rgba[offset + 1]),
                    static_cast<unsigned>(frame.rgba[offset + 2])});
        }
        out << '}';
    }
    out << "]}\n";
    out.close();
    return out.good();
}

bool writeScreenshot(const std::filesystem::path& path, const ar::runtime::FrameScreenshot& image) {
    std::ofstream stream(path, std::ios::binary);
    if (!stream) {
        return false;
    }
    const int written = stbi_write_png_to_func(
        [](void* context, void* bytes, int size) {
            static_cast<std::ofstream*>(context)->write(static_cast<const char*>(bytes), size);
        },
        &stream,
        static_cast<int>(image.width),
        static_cast<int>(image.height),
        4,
        image.rgba.data(),
        static_cast<int>(image.width * 4));
    stream.close();
    return written != 0 && static_cast<bool>(stream);
}

void printError(const ar::core::Error& error) {
    std::fprintf(stderr, "%s: %s", ar::core::toString(error.category), error.message.c_str());
    if (error.origin) {
        std::fprintf(
            stderr,
            " (%s %lld)",
            error.origin->domain.c_str(),
            static_cast<long long>(error.origin->code));
    }
    std::fputc('\n', stderr);
}

void reportEndErrors(const ar::core::EndResult& result) {
    if (result.primaryError) {
        printError(*result.primaryError);
    }
    for (const auto& error : result.cleanupErrors) {
        printError(error);
    }
    for (const auto& error : result.diagnosticErrors) {
        printError(error);
    }
}

void closeAndReport(ar::runtime::RuntimeSession& session) {
    reportEndErrors(session.close());
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return std::string(text.begin(), text.end());
}

// Builds the read-only per-frame UI snapshot. Borrowed pointers (outline, renderConfig) remain
// valid strictly until ApplyEdits begins on the same frame.
ar::app::EditorFrameInput buildEditorFrameInput(
    ar::runtime::RuntimeSession& session,
    const ar::app::EditorShell& shell,
    const ar::render::FreeCameraController& freeCamera,
    const ar::runtime::FrameInputSnapshot& frameInput,
    float deltaSeconds,
    double lastCpuFrameMs,
    const std::string& sceneRef,
    bool descriptorHeap,
    bool hasShowcaseSky,
    const std::filesystem::path& presetDir,
    const std::filesystem::path& assetDir,
    const ar::app::RenderConfigStore& renderConfig) {
    ar::app::EditorFrameInput editorInput{};
    editorInput.deltaSeconds = deltaSeconds;
    editorInput.windowInput = frameInput;
    editorInput.viewport = session.viewportSnapshot();
    editorInput.outline = &session.sceneOutline();
    const auto currentSel = shell.selection();
    if (currentSel.valid() && currentSel.sceneGeneration == editorInput.outline->sceneGeneration) {
        editorInput.selectedNodeDetails = session.findSceneNode(currentSel.objectId);
        editorInput.selectedMaterial = session.findNodeMaterial(currentSel.objectId);
    }
    editorInput.diagnosticsSnapshot = session.recentDiagnostics();
    editorInput.sceneRef = sceneRef;
    editorInput.bindingPath =
        descriptorHeap ? "Vulkan 1.4 Descriptor Heap" : "Vulkan 1.3 Descriptor Set";
    editorInput.deviceName = session.report().deviceName;
    editorInput.instanceCount = session.activeInstanceCount();
    editorInput.cpuTimings = session.lastCpuTimings();
    editorInput.appFrameMs = lastCpuFrameMs;
    editorInput.gpuTimings = session.latestGpuTimings();
    editorInput.frameProfile = session.latestFrameProfile();
    editorInput.mainViewHistoryStats = session.mainViewHistoryStats();
    editorInput.activeCamera = session.activeCamera().value_or(freeCamera.camera());
    editorInput.activeExposureEV = session.activeExposureEV();
    editorInput.activePostProcess = session.activePostProcess();
    editorInput.activeTransparencyMode = session.activeTransparencyMode();
    editorInput.oitSupport = session.oitSupport();
    editorInput.gtaoDepthComputeSupport = session.gtaoDepthComputeSupport();
    editorInput.gtaoComputeSupport = session.gtaoComputeSupport();
    editorInput.gtaoTemporalSupport = session.gtaoTemporalSupport();
    editorInput.sharpenSupport = session.sharpenSupport();
    editorInput.activeLight =
        session.activeDirectionalLight().value_or(ar::render::defaultDirectionalLight());
    editorInput.activeSceneLightOverride = session.sceneDirectionalLightOverride();
    editorInput.activeShadowSettings = session.activeShadowSettings();
    editorInput.activeHzbSettings = session.activeHzbSettings();
    editorInput.hzbSupport = session.hzbSupport();
    editorInput.shadowsSupported = session.shadowsAvailable();
    editorInput.activeViewMode = session.activeDebugView();
    editorInput.activeSkySettings = session.activeSkySettings();
    editorInput.environmentStatus = session.environmentStatus();
    editorInput.defaultHdrPath = hasShowcaseSky
                                     ? std::filesystem::path("assets/sky_lake_mountains.hdr")
                                     : std::filesystem::path("assets/studio_sky.hdr");
    editorInput.presetDirectory = presetDir;
    editorInput.assetRoot = assetDir;
    editorInput.renderConfig = &renderConfig.snapshot();
    return editorInput;
}

[[nodiscard]] std::expected<void, ar::core::Error> updateInteractiveCamera(
    ar::runtime::RuntimeSession& session,
    ar::app::EditorShell& editorShell,
    ar::render::FreeCameraController& freeCamera,
    ar::platform::CursorMode& cursorMode,
    const ar::app::EditorFrameActions& actions,
    float deltaSeconds) {
    const auto input = session.sampleCameraInput();
    if (!input) {
        return std::unexpected(input.error());
    }
    if (input->escapePressed && !actions.escapeConsumed) {
        editorShell.requestExit();
    }
    if (actions.desiredCursorMode != cursorMode) {
        if (auto changed = session.setCursorMode(actions.desiredCursorMode); !changed) {
            return std::unexpected(changed.error());
        }
        cursorMode = actions.desiredCursorMode;
    }
    const ar::render::FreeCameraInput cameraInput{
        input->moveForward,
        input->moveBackward,
        input->moveLeft,
        input->moveRight,
        input->moveUp,
        input->moveDown,
        input->sprint,
        actions.cameraRoamActive,
        actions.discardFirstCursorDelta ? 0.F : static_cast<float>(input->cursorDeltaX),
        actions.discardFirstCursorDelta ? 0.F : static_cast<float>(input->cursorDeltaY),
        static_cast<float>(input->scrollDeltaY)};
    const auto nextCamera = freeCamera.update(cameraInput, deltaSeconds);
    return session.setCamera(nextCamera);
}

} // namespace

std::expected<ar::app::EditorApp::InteractiveStageResult, ar::core::Error>
ar::app::EditorApp::stepInteractiveStage(
    runtime::RuntimeSession& session,
    EditorWorkspace& workspace,
    RenderConfigStore& renderConfig,
    const FrameLoopConfig& config,
    FrameLoopState& state,
    float deltaSeconds,
    bool capture) {
    InteractiveStageResult result{};
    auto& freeCamera = workspace.camera;
    auto& editorShell = workspace.shell;
    if (!config.interactive || !freeCamera || !editorShell) {
        return result;
    }

    auto inputFrame = session.beginInputFrame();
    if (!inputFrame) {
        return std::unexpected(inputFrame.error());
    }
    const auto& frameInput = inputFrame->input();
    if (frameInput.closeRequested) {
        session.cancelCloseRequest();
        editorShell->requestExit();
    }
    if (frameInput.minimized || frameInput.framebufferSize.width == 0 ||
        frameInput.framebufferSize.height == 0) {
        result.inputFrame = std::move(*inputFrame);
        return result;
    }

    // 2. BuildUi: construct narrow read-only snapshot and produce frame actions & overlay.
    EditorFrameInput editorInput = buildEditorFrameInput(
        session,
        *editorShell,
        *freeCamera,
        frameInput,
        deltaSeconds,
        state.lastCpuFrameMs,
        config.sceneRef,
        config.options.descriptorHeap,
        config.hasShowcaseSky,
        config.presetDir,
        config.assetDir,
        renderConfig);
    if (!config.options.frames) {
        editorInput.sceneLibraryRoot = config.paths.content;
    }
    auto actions = editorShell->tick(editorInput);

    // 3. ApplyEdits: execute queued commands and document/panel actions before present.
    // Any early exit or error return below automatically ends the polled input cycle via
    // InputFrameScope's destructor.
    const EditorActionEnvironment actionEnv{
        config.assetDir, config.paths.presets, config.sceneRef, workspace.initialCamera};
    const auto actionResult = processEditorActions(
        EditorActionContext{
            session, *editorShell, config.document, renderConfig, *freeCamera, actionEnv},
        actions);
    if (!actionResult) {
        return std::unexpected(actionResult.error());
    }
    if (*actionResult == EditorActionOutcome::ExitRequested) {
        result.disposition = StepDisposition::ExitRequested;
        return result;
    }
    if (actions.openScene) {
        if (editorShell->isSceneDirty() || editorShell->commands().hasActivePreview()) {
            editorShell->setStatus(false, "Save pending edits before switching scenes.");
        } else {
            state.next = actions.openScene;
            result.disposition = StepDisposition::ExitRequested;
            return result;
        }
    }

    // 4. UpdateView: sample camera input, handle Escape/cursor mode, and advance camera.
    if (auto camOk = updateInteractiveCamera(
            session, *editorShell, *freeCamera, workspace.cursorMode, actions, deltaSeconds);
        !camOk) {
        return std::unexpected(camOk.error());
    }

    if (!actions.pureViewportMode) {
        result.nextViewport = actions.requestedViewport;
    }
    if (!capture && !actions.pureViewportMode && !actions.drawList.commands.empty()) {
        result.overlay.emplace(std::move(actions.drawList));
    }
    result.inputFrame = std::move(*inputFrame);
    return result;
}

std::expected<ar::app::StepOutcome, ar::core::Error> ar::app::EditorApp::presentFrameStep(
    runtime::RuntimeSession& session,
    EditorWorkspace& workspace,
    FrameLoopState& state,
    std::chrono::steady_clock::time_point frameStart,
    bool capture,
    runtime::FrameScreenshot& screenshot,
    InteractiveStageResult& interactive) {
    AR_PROFILE_SCOPE_N("ar_engine::presentFrame");
    const render::OverlayDrawList* overlayPtr =
        interactive.overlay ? &*interactive.overlay : nullptr;
    render::FrameScreenshot* screenshotPtr = capture ? &screenshot : nullptr;
    const auto frame = interactive.inputFrame
                           ? interactive.inputFrame->present(screenshotPtr, overlayPtr)
                           : session.presentFrame(
                                 ar::runtime::PresentFrameRequest{
                                     .screenshot = screenshotPtr,
                                     .overlay = overlayPtr,
                                     .pollPolicy = ar::runtime::EventPollPolicy::PollAtEntry,
                                 });
    if (!frame) {
        return std::unexpected(frame.error());
    }
    const ar::runtime::FrameStatus frameStatus = *frame;
    if (frameStatus == ar::runtime::FrameStatus::Closed) {
        if (workspace.shell) {
            session.cancelCloseRequest();
            workspace.shell->requestExit();
            return StepOutcome{StepDisposition::Continue, frameStatus};
        }
        return StepOutcome{StepDisposition::ExitRequested, frameStatus};
    }
    if (frameStatus == ar::runtime::FrameStatus::Presented) {
        ++state.presentedFrames;
        const auto frameEnd = std::chrono::steady_clock::now();
        state.lastCpuFrameMs =
            std::chrono::duration<double, std::milli>(frameEnd - frameStart).count();
        AR_PROFILE_FRAME();
    }
    return StepOutcome{StepDisposition::Continue, frameStatus};
}

std::expected<ar::app::StepOutcome, ar::core::Error> ar::app::EditorApp::tickFrame(
    runtime::RuntimeSession& session,
    EditorWorkspace& workspace,
    RenderConfigStore& renderConfig,
    const FrameLoopConfig& config,
    FrameLoopState& state,
    runtime::FrameScreenshot& screenshot) {
    // 1. BeginFrame: sample frame timing and decide capture target.
    ++state.tickCount;
    const auto frameStart = std::chrono::steady_clock::now();
    const float deltaSeconds =
        std::chrono::duration<float>(frameStart - state.lastFrameTime).count();
    state.lastFrameTime = frameStart;

    const bool capture = (config.options.screenshot || config.options.gbufferProbes) &&
                         config.options.frames &&
                         (state.presentedFrames + 1u == *config.options.frames);

    // 2–4. Interactive stages: PollInput -> BuildUi -> ApplyEdits -> UpdateView.
    auto interactive = stepInteractiveStage(
        session, workspace, renderConfig, config, state, deltaSeconds, capture);
    if (!interactive) {
        return std::unexpected(interactive.error());
    }
    if (interactive->disposition == StepDisposition::ExitRequested) {
        return StepOutcome{StepDisposition::ExitRequested, std::nullopt};
    }

    // 5. RenderAndPresent: submit frame with optional capture target and UI overlay.
    const auto presented =
        presentFrameStep(session, workspace, state, frameStart, capture, screenshot, *interactive);
    if (!presented) {
        return std::unexpected(presented.error());
    }
    if (presented->disposition == StepDisposition::ExitRequested ||
        presented->presentStatus == ar::runtime::FrameStatus::Closed) {
        return *presented;
    }

    // 6. Post-present maintenance: executed for both Presented and Paused; skipped on Closed/Error.
    workspace.afterPresent(session.viewportResources(), interactive->nextViewport);
    return *presented;
}

int ar::app::EditorApp::run(
    const LaunchOptions& launchOptions, const AppPaths& appPaths, bool hasExplicitSceneArg) {
    auto current = launchOptions;
    std::optional<LaunchOptions> previous;
    bool previousExplicit = false;
    for (;;) {
        std::optional<std::filesystem::path> next;
        bool started = false;
        const int result = runScene(current, appPaths, hasExplicitSceneArg, next, started);
        if (!started && result != 0 && previous) {
            std::fputs("Scene startup failed. Reopening previous scene.\n", stderr);
            current = std::move(*previous);
            previous.reset();
            hasExplicitSceneArg = previousExplicit;
            continue;
        }
        if (result != 0 || !next) {
            return result;
        }
        // runScene has already closed the workspace and released the old GPU resources.
        previous = current;
        previousExplicit = hasExplicitSceneArg;
        current.scene = *next;
        current.assetRoot = next->parent_path() / "assets";
        hasExplicitSceneArg = true;
    }
}

int ar::app::EditorApp::runScene(
    const LaunchOptions& launchOptions,
    const AppPaths& appPaths,
    bool hasExplicitSceneArg,
    std::optional<std::filesystem::path>& next,
    bool& started) {
    const auto* options = &launchOptions;
    const auto* paths = &appPaths;
    const auto timestamp = std::chrono::system_clock::now().time_since_epoch().count();
    const auto startup = ar::app::resolveEditorStartup(
        *options, *paths, hasExplicitSceneArg, "engine-" + std::to_string(timestamp));
    if (!startup) {
        std::fprintf(stderr, "%s\n", startup.error().c_str());
        return 1;
    }
    const ar::app::StartupDisplayMode startupMode = startup->displayMode;
    const bool interactive = startup->interactive;
    const ar::app::DocumentService document(startup->sceneFile);
    const std::filesystem::path& sceneFile = startup->sceneFile;
    const std::filesystem::path& assetDir = startup->assetDir;
    const std::filesystem::path& writableOutput = startup->outputDir;
    const bool hasShowcaseSky = startup->hasShowcaseSky;

    auto session = ar::runtime::RuntimeSession::start(startup->runtime);
    if (!session) {
        reportEndErrors(session.error().endResult);
        return 1;
    }
    if (auto loaded = (*session)->openStaticScene(sceneFile); !loaded) {
        printError(loaded.error());
        closeAndReport(**session);
        return 1;
    }
    {
        const auto packed = ar::render::packEnvironmentLighting(
            ar::render::bakeEnvironmentLighting(startup->initialEnvironmentPreset));
        if (auto loaded = (*session)->replaceEnvironment(
                {packed.diffuse, packed.specular, packed.brdf}, false);
            !loaded) {
            printError(loaded.error());
            closeAndReport(**session);
            return 1;
        }
    }

    // For interactive Showcase startup, automatically load the LearnOpenGL-style skybox HDR and
    // enable crisp default Bloom + FXAA so the first frame looks complete out of the box.
    if (hasShowcaseSky) {
        ar::runtime::EnvironmentRequest envReq{};
        envReq.kind = ar::runtime::EnvironmentSourceKind::HdrFile;
        envReq.hdrPath = startup->showcaseSkyHdr;
#ifdef NDEBUG
        envReq.bakeSettings.skyboxExtent = 1024u;
        envReq.bakeSettings.maxBakeBytes = 128u * 1024u * 1024u;
#else
        envReq.bakeSettings.skyboxExtent = 512u;
#endif
        ar::runtime::SkySettings skySettings{};
        skySettings.renderSkybox = true;
        skySettings.intensity = 1.15F;
        skySettings.rotationRadians = 0.0F;
        envReq.applySkySettings = skySettings;
        if (auto req = (*session)->requestEnvironment(envReq); !req) {
            std::fprintf(
                stderr, "showcase environment request failed: %s\n", req.error().message.c_str());
        }
    }

    // Layered INI + CVar render configuration: Factory -> SceneBaseline -> Project -> User.
    RenderConfigStore renderConfig{};
    const auto configDir = writableOutput / "editor" / "config";
    const auto configReport = renderConfig.load(
        startup->renderConfigBaseline,
        paths->config / "rendering.ini",
        configDir / "user.ini",
        configDir / "default.ini",
        (*session)->activePostProcess(),
        (*session)->activeShadowSettings(),
        (*session)->activeHzbSettings());
    for (const auto& warn : configReport.warnings) {
        std::fprintf(
            stderr,
            "render config warning (%s:%zu key=%s): %s\n",
            pathToUtf8(warn.file).c_str(),
            warn.line,
            warn.key.c_str(),
            warn.message.c_str());
    }
    for (const auto& err : configReport.errors) {
        std::fprintf(
            stderr,
            "render config error (%s:%zu key=%s): %s\n",
            pathToUtf8(err.file).c_str(),
            err.line,
            err.key.c_str(),
            err.message.c_str());
    }
    if (auto ppOk = (*session)->setPostProcess(configReport.resolved); !ppOk) {
        std::fprintf(
            stderr, "render config post-process setup failed: %s\n", ppOk.error().message.c_str());
    }
    if (auto shOk = (*session)->setShadowSettings(configReport.resolvedShadow); !shOk) {
        std::fprintf(
            stderr, "render config shadow setup failed: %s\n", shOk.error().message.c_str());
    }
    if (auto hzbOk = (*session)->setHzbSettings(configReport.resolvedHzb); !hzbOk) {
        std::fprintf(
            stderr, "render config occlusion setup failed: %s\n", hzbOk.error().message.c_str());
    }

    const std::string& sceneRef = startup->sceneRef;
    const std::filesystem::path presetDir = writableOutput / "presets";
    const ar::core::BuildInfo& build = ar::core::buildInfo();
    const char* uiModeLabel =
        startupMode == ar::app::StartupDisplayMode::EditorWorkbench ? "editor-workbench"
        : startupMode == ar::app::StartupDisplayMode::PureViewport  ? "pure-viewport"
                                                                    : "direct-automated";
    std::printf(
        "build_id=%s\nbuild_config=%s\nscene=%s\nasset_root=%s\noutput_dir=%s\nbinding=%s\n"
        "shadows=on\nshadow_resolution=%u\nfree_camera=%s\nui_mode=%s\n",
        build.buildId.c_str(),
        build.configuration.c_str(),
        pathToUtf8(sceneFile).c_str(),
        pathToUtf8(assetDir).c_str(),
        pathToUtf8(writableOutput).c_str(),
        options->descriptorHeap ? "descriptor-heap" : "set",
        startup->shadowResolution,
        interactive ? "on" : "off",
        uiModeLabel);
    std::fflush(stdout);

    auto workspace = EditorWorkspace::create(**session, interactive, writableOutput, startupMode);
    if (!workspace) {
        printError(workspace.error());
        closeAndReport(**session);
        return 1;
    }
    const FrameLoopConfig loopConfig{
        *options, *paths, document, assetDir, presetDir, sceneRef, interactive, hasShowcaseSky};
    started = true;
    FrameLoopState loopState{};
    ar::runtime::FrameScreenshot screenshot;
    std::optional<ar::core::Error> fatalError;
    while (!options->frames || loopState.presentedFrames < *options->frames) {
        const auto step =
            tickFrame(**session, *workspace, renderConfig, loopConfig, loopState, screenshot);
        if (!step) {
            fatalError = step.error();
            break;
        }
        if (step->disposition == StepDisposition::ExitRequested) {
            break;
        }
    }

    // Deterministic teardown order: close EditorWorkspace (cancel previews, save prefs/layout,
    // unregister thumbnails, destroy ImGuiContext, restore cursor) before RuntimeSession::close().
    workspace->close(**session);
    assert(!workspace->shell);
    const ar::core::EndResult result = (*session)->close();
    if (fatalError) {
        printError(*fatalError);
        reportEndErrors(result);
        return 1;
    }
    std::printf("presented_frames=%llu\n", loopState.presentedFrames);
    reportEndErrors(result);
    if (result.result != ar::core::ResultKind::Success) {
        return 1;
    }
    next = loopState.next;
    if (options->frames && loopState.presentedFrames != *options->frames) {
        std::fputs("window closed before the requested frame count\n", stderr);
        return 1;
    }
    if (options->screenshot && !writeScreenshot(*options->screenshot, screenshot)) {
        std::fwprintf(stderr, L"Could not write screenshot: %ls\n", options->screenshot->c_str());
        return 1;
    }
    if (options->gbufferProbes && !writeGBufferProbes(*options->gbufferProbes, screenshot)) {
        std::fputs("could not write GBuffer probes\n", stderr);
        return 1;
    }
    return 0;
}
