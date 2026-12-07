#include "runtime/PresentationTypes.h"
#include "editor/AppPaths.h"
#include "editor/app/EditorApp.h"
#include "editor/app/EditorWorkspace.h"
#include "editor/BenchmarkRun.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Profile.h"
#include "editor/AssetImporter.h"
#include "editor/EditorShell.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "render/DirectionalShadow.h"
#include "render/EnvironmentLighting.h"
#include "render/FreeCameraController.h"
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

constexpr std::uint32_t kDefaultShadowResolution = 2048u;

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

int ar::app::EditorApp::run(
    const LaunchOptions& launchOptions, const AppPaths& appPaths, bool hasExplicitSceneArg) {
    static_cast<void>(hasExplicitSceneArg);
    const auto* options = &launchOptions;
    const auto* paths = &appPaths;
    const ar::app::StartupDisplayMode startupMode = ar::app::resolveStartupDisplayMode(*options);
    const bool interactive = (startupMode != ar::app::StartupDisplayMode::DirectAutomated);

    const auto sceneFile = ar::app::requireReadableFile(options->scene, "scene file");
    if (!sceneFile) {
        std::fprintf(stderr, "%s\n", sceneFile.error().c_str());
        return 1;
    }
    const ar::app::DocumentService document(*sceneFile);
    const auto assetDir = ar::app::requireReadableDirectory(options->assetRoot, "asset root");
    if (!assetDir) {
        std::fprintf(stderr, "%s\n", assetDir.error().c_str());
        return 1;
    }
    const auto shaderDir = ar::app::requireReadableDirectory(paths->shaders, "shader directory");
    if (!shaderDir) {
        std::fprintf(stderr, "%s\n", shaderDir.error().c_str());
        return 1;
    }
    const auto writableOutput =
        ar::app::verifyWritableDirectory(options->output, "output directory");
    if (!writableOutput) {
        std::fprintf(stderr, "%s\n", writableOutput.error().c_str());
        return 1;
    }

    ar::runtime::RuntimeConfig config;
    config.mode = options->descriptorHeap ? ar::runtime::QueryMode::RequireProduct
                                          : ar::runtime::QueryMode::Development;
    config.query.requestedApi =
        options->descriptorHeap ? ar::runtime::kApiVersion1_4 : ar::runtime::makeApiVersion(1, 3);
    config.query.createGraphicsDevice = true;
    config.query.enableDescriptorHeap = options->descriptorHeap;
    config.query.enableSetBinding = !options->descriptorHeap;
    config.query.enableGBuffer = true;
    config.query.enableScreenshot =
        options->screenshot.has_value() || options->gbufferProbes.has_value();
    config.staticAssetRoot = *assetDir;
    config.shaderDirectory = *shaderDir;

    config.query.staticIndirect.emplace();
    config.query.staticIndirect->capacity = UINT32_MAX;
    config.query.deferredLighting.emplace();
    config.query.deferredLighting->exposureEV = 0.F;
    config.query.deferredLighting->environmentLighting = true;
    config.query.deferredLighting->shadow.emplace();
    config.query.deferredLighting->shadow->resolution = kDefaultShadowResolution;

    config.window.emplace();
    config.window->title = "AR Engine";
    config.window->visible = options->visible;
    config.diagnostics.outputRoot = options->output;
    const auto timestamp = std::chrono::system_clock::now().time_since_epoch().count();
    config.diagnostics.runId = "engine-" + std::to_string(timestamp);

    auto session = ar::runtime::RuntimeSession::start(config);
    if (!session) {
        reportEndErrors(session.error().endResult);
        return 1;
    }
    if (auto loaded = (*session)->openStaticScene(*sceneFile); !loaded) {
        printError(loaded.error());
        closeAndReport(**session);
        return 1;
    }
    {
        const auto packed = ar::render::packEnvironmentLighting(
            ar::render::bakeEnvironmentLighting(ar::render::EnvironmentPreset::Directional));
        if (auto loaded = (*session)->replaceEnvironment(
                {packed.diffuse, packed.specular, packed.brdf}, false);
            !loaded) {
            printError(loaded.error());
            closeAndReport(**session);
            return 1;
        }
    }

    const std::string sceneRef = sceneReferenceFor(*sceneFile, paths->content);
    const std::filesystem::path presetDir = *writableOutput / "presets";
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
        pathToUtf8(*sceneFile).c_str(),
        pathToUtf8(*assetDir).c_str(),
        pathToUtf8(*writableOutput).c_str(),
        options->descriptorHeap ? "descriptor-heap" : "set",
        kDefaultShadowResolution,
        interactive ? "on" : "off",
        uiModeLabel);
    std::fflush(stdout);

    auto workspace = EditorWorkspace::create(**session, interactive, *writableOutput, startupMode);
    if (!workspace) {
        printError(workspace.error());
        closeAndReport(**session);
        return 1;
    }
    const auto closeApp = [&] {
        workspace->close(**session);
        assert(!workspace->shell);
        closeAndReport(**session);
    };
    auto& freeCamera = workspace->camera;
    auto& initialSceneCamera = workspace->initialCamera;
    auto& editorShell = workspace->shell;
    auto& cursorMode = workspace->cursorMode;
    auto lastFrameTime = std::chrono::steady_clock::now();
    double lastCpuFrameMs = 0;

    unsigned long long presented = 0;
    ar::runtime::FrameScreenshot screenshot;
    while (!options->frames || presented < *options->frames) {
        const auto frameStart = std::chrono::steady_clock::now();
        const float deltaSeconds = std::chrono::duration<float>(frameStart - lastFrameTime).count();
        lastFrameTime = frameStart;

        const bool capture = (options->screenshot || options->gbufferProbes) && options->frames &&
                             presented + 1 == *options->frames;
        std::optional<ar::runtime::OverlayDrawList> overlayDraw;
        std::optional<ar::runtime::ViewportRequest> nextViewportRequest;
        bool polledThisFrame = false;

        if (interactive && freeCamera && editorShell) {
            const auto frameInput = (*session)->pollFrameInput();
            if (!frameInput) {
                printError(frameInput.error());
                closeApp();
                return 1;
            }
            polledThisFrame = true;
            if (frameInput->closeRequested) {
                (*session)->cancelCloseRequest();
                editorShell->requestExit();
            }
            if (!frameInput->minimized && frameInput->framebufferSize.width > 0 &&
                frameInput->framebufferSize.height > 0) {
                ar::app::EditorFrameInput editorInput{};
                editorInput.deltaSeconds = deltaSeconds;
                editorInput.windowInput = *frameInput;
                editorInput.viewport = (*session)->viewportSnapshot();
                editorInput.outline = &(*session)->sceneOutline();
                const auto currentSel = editorShell->selection();
                if (currentSel.valid() &&
                    currentSel.sceneGeneration == editorInput.outline->sceneGeneration) {
                    editorInput.selectedNodeDetails =
                        (*session)->findSceneNode(currentSel.objectId);
                    editorInput.selectedMaterial =
                        (*session)->findNodeMaterial(currentSel.objectId);
                }
                editorInput.diagnosticsSnapshot = (*session)->recentDiagnostics();
                editorInput.sceneRef = sceneRef;
                editorInput.bindingPath = options->descriptorHeap ? "Vulkan 1.4 Descriptor Heap"
                                                                  : "Vulkan 1.3 Descriptor Set";
                editorInput.deviceName = (*session)->report().deviceName;
                editorInput.instanceCount = (*session)->activeInstanceCount();
                editorInput.cpuTimings = (*session)->lastCpuTimings();
                editorInput.appFrameMs = lastCpuFrameMs;
                editorInput.gpuTimings = (*session)->latestGpuTimings();
                editorInput.activeCamera =
                    (*session)->activeCamera().value_or(freeCamera->camera());
                editorInput.activeExposureEV = (*session)->activeExposureEV();
                editorInput.activePostProcess = (*session)->activePostProcess();
                editorInput.activeLight = (*session)->activeDirectionalLight().value_or(
                    ar::render::defaultDirectionalLight());
                editorInput.shadowsSupported = true;
                editorInput.activeViewMode = (*session)->activeDebugView();
                editorInput.activeSkySettings = (*session)->activeSkySettings();
                editorInput.environmentStatus = (*session)->environmentStatus();
                editorInput.defaultHdrPath = std::filesystem::path("assets/studio_sky.hdr");
                editorInput.presetDirectory = presetDir;
                editorInput.assetRoot = *assetDir;

                auto actions = editorShell->tick(editorInput);
                const auto actionResult = processActions(
                    **session,
                    *editorShell,
                    *freeCamera,
                    actions,
                    document,
                    *assetDir,
                    paths->presets,
                    sceneRef,
                    initialSceneCamera);
                if (!actionResult) {
                    printError(actionResult.error());
                    closeApp();
                    return 1;
                }
                if (*actionResult) {
                    break;
                }

                const auto input = (*session)->sampleCameraInput();
                if (!input) {
                    printError(input.error());
                    closeApp();
                    return 1;
                }
                if (input->escapePressed && !actions.escapeConsumed) {
                    break;
                }
                if (actions.desiredCursorMode != cursorMode) {
                    if (auto changed = (*session)->setCursorMode(actions.desiredCursorMode);
                        !changed) {
                        printError(changed.error());
                        closeApp();
                        return 1;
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
                const auto nextCamera = freeCamera->update(cameraInput, deltaSeconds);
                if (auto updated = (*session)->setCamera(nextCamera); !updated) {
                    printError(updated.error());
                    closeApp();
                    return 1;
                }

                if (!actions.pureViewportMode) {
                    nextViewportRequest = actions.requestedViewport;
                }
                if (!capture && !actions.pureViewportMode && !actions.drawList.commands.empty()) {
                    overlayDraw.emplace(std::move(actions.drawList));
                }
            }
        }

        {
            AR_PROFILE_SCOPE_N("ar_engine::presentFrame");
            const auto frame = (*session)->presentFrame(
                capture ? &screenshot : nullptr,
                overlayDraw ? &*overlayDraw : nullptr,
                !polledThisFrame);
            if (!frame) {
                printError(frame.error());
                break;
            }
            if (*frame == ar::runtime::FrameStatus::Closed) {
                if (editorShell) {
                    (*session)->cancelCloseRequest();
                    editorShell->requestExit();
                    continue;
                }
                break;
            }
            if (*frame == ar::runtime::FrameStatus::Presented) {
                ++presented;
                const auto frameEnd = std::chrono::steady_clock::now();
                lastCpuFrameMs =
                    std::chrono::duration<double, std::milli>(frameEnd - frameStart).count();
                AR_PROFILE_FRAME();
            }
        }

        workspace->afterPresent(**session, nextViewportRequest);
    }
    workspace->close(**session);
    assert(!workspace->shell);
    const ar::core::EndResult result = (*session)->close();
    std::printf("presented_frames=%llu\n", presented);
    reportEndErrors(result);
    if (result.result != ar::core::ResultKind::Success) {
        return 1;
    }
    if (options->frames && presented != *options->frames) {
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
