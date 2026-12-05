#include "AppPaths.h"
#include "BenchmarkRun.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Profile.h"
#include "editor/AssetImporter.h"
#include "editor/EditorShell.h"
#include "render/DirectionalShadow.h"
#include "render/EnvironmentLighting.h"
#include "render/FreeCameraController.h"
#include "runtime/ObservationSettings.h"
#include "runtime/RuntimeSession.h"

#include <array>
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

bool writeGBufferProbes(const std::filesystem::path& path, const ar::rhi::FrameScreenshot& frame) {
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

bool writeScreenshot(const std::filesystem::path& path, const ar::rhi::FrameScreenshot& image) {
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

int wmain(int argc, wchar_t** argv) {
#ifdef _WIN32
    ::SetConsoleOutputCP(CP_UTF8);
#endif
    const auto exeDir = ar::app::currentExecutableDirectory();
    if (!exeDir) {
        std::fprintf(stderr, "%s\n", exeDir.error().c_str());
        return 1;
    }
    std::vector<std::wstring_view> args;
    if (argc > 1) {
        args.reserve(static_cast<std::size_t>(argc - 1));
        for (int index = 1; index < argc; ++index) {
            args.emplace_back(argv[index]);
        }
    }

    const auto explicitOutput = ar::app::extractExplicitOutputArg(args);
    std::filesystem::path baseOutput;
    if (explicitOutput) {
        baseOutput = *explicitOutput;
    } else {
        const auto defaultOutput = ar::app::defaultOutputDirectoryFor(*exeDir);
        if (!defaultOutput) {
            std::fprintf(stderr, "%s\n", defaultOutput.error().c_str());
            return 1;
        }
        baseOutput = *defaultOutput;
    }
    const auto paths = ar::app::resolveAppPaths(*exeDir, explicitOutput, baseOutput);
    if (!paths) {
        std::fprintf(stderr, "%s\n", paths.error().c_str());
        return 1;
    }

    const auto options = ar::app::parseLaunchOptions(args, *paths);
    if (!options) {
        const auto usage = ar::app::launchUsageText();
        std::fwrite(usage.data(), 1, usage.size(), stderr);
        return 2;
    }

    if (options->benchmarkSpec) {
        const auto benchConfig = ar::app::loadBenchmarkConfig(*options->benchmarkSpec, *paths);
        if (!benchConfig) {
            std::fprintf(stderr, "%s\n", benchConfig.error().c_str());
            return 2;
        }
        return ar::app::runBenchmark(*benchConfig, *paths);
    }

    const auto sceneFile = ar::app::requireReadableFile(options->scene, "scene file");
    if (!sceneFile) {
        std::fprintf(stderr, "%s\n", sceneFile.error().c_str());
        return 1;
    }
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

    const ar::app::StartupDisplayMode startupMode = ar::app::resolveStartupDisplayMode(*options);
    const bool interactive = (startupMode != ar::app::StartupDisplayMode::DirectAutomated);

    ar::runtime::RuntimeConfig config;
    config.mode = options->descriptorHeap ? ar::runtime::QueryMode::RequireProduct
                                          : ar::runtime::QueryMode::Development;
    config.query.requestedApi =
        options->descriptorHeap ? ar::rhi::kApiVersion1_4 : ar::rhi::makeApiVersion(1, 3);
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

    std::optional<ar::render::FreeCameraController> freeCamera;
    std::optional<ar::render::StaticCamera> initialSceneCamera;
    std::unique_ptr<ar::app::EditorShell> editorShell;
    ar::platform::CursorMode cursorMode = ar::platform::CursorMode::Normal;
    auto lastFrameTime = std::chrono::steady_clock::now();
    double lastCpuFrameMs = 0.0;

    if (interactive) {
        initialSceneCamera = (*session)->activeCamera();
        if (!initialSceneCamera) {
            std::fputs("free camera requires an active scene camera\n", stderr);
            closeAndReport(**session);
            return 1;
        }
        auto controller = ar::render::FreeCameraController::create(*initialSceneCamera);
        if (!controller) {
            printError(controller.error());
            closeAndReport(**session);
            return 1;
        }
        freeCamera = std::move(*controller);

        ar::app::EditorShellConfig shellConfig{};
        shellConfig.storageDirectory = *writableOutput / "editor";
        shellConfig.initialPureViewport =
            (startupMode == ar::app::StartupDisplayMode::PureViewport);
        editorShell = std::make_unique<ar::app::EditorShell>(std::move(shellConfig));

        const auto fontBuilt = editorShell->buildFontAtlas();
        if (auto uploaded = (*session)->uploadOverlayFont(fontBuilt.atlas); !uploaded) {
            printError(uploaded.error());
            closeAndReport(**session);
            return 1;
        }
        ar::core::Event fontEvent{};
        fontEvent.level = fontBuilt.info.fallbackToBuiltin ? ar::core::LogLevel::Warning
                                                           : ar::core::LogLevel::Info;
        fontEvent.module = "editor";
        fontEvent.eventId = "editor.font.loaded";
        fontEvent.message =
            "font=" + fontBuilt.info.fontName +
            " atlas=" + std::to_string(fontBuilt.info.atlasWidth) + "x" +
            std::to_string(fontBuilt.info.atlasHeight) +
            (fontBuilt.info.fallbackToBuiltin ? (" fallback=" + fontBuilt.info.reason) : "");
        static_cast<void>((*session)->emitDiagnostic(fontEvent));

        const auto initialOutputMode = editorShell->pureViewportMode()
                                           ? ar::rhi::SceneOutputMode::Direct
                                           : ar::rhi::SceneOutputMode::EditorViewport;
        if (auto modeSet = (*session)->setSceneOutputMode(initialOutputMode); !modeSet) {
            printError(modeSet.error());
            closeAndReport(**session);
            return 1;
        }
    }

    unsigned long long presented = 0;
    ar::rhi::FrameScreenshot screenshot;
    while (!options->frames || presented < *options->frames) {
        const auto frameStart = std::chrono::steady_clock::now();
        const float deltaSeconds = std::chrono::duration<float>(frameStart - lastFrameTime).count();
        lastFrameTime = frameStart;

        const bool capture = (options->screenshot || options->gbufferProbes) && options->frames &&
                             presented + 1 == *options->frames;
        std::optional<ar::rhi::OverlayDrawList> overlayDraw;
        std::optional<ar::rhi::ViewportRequest> nextViewportRequest;
        bool polledThisFrame = false;

        if (interactive && freeCamera && editorShell) {
            const auto frameInput = (*session)->pollFrameInput();
            if (!frameInput) {
                printError(frameInput.error());
                closeAndReport(**session);
                return 1;
            }
            polledThisFrame = true;
            if (frameInput->closeRequested) {
                break;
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
                if (actions.requestSaveAndExit) {
                    if (sceneFile && !sceneFile->empty()) {
                        static_cast<void>(editorShell->commitActiveMaterialPreview());
                        static_cast<void>(editorShell->commitActiveTransformPreview());
                        if (auto saved = (*session)->saveStaticScene(*sceneFile); !saved) {
                            editorShell->notifySceneSaved(false, saved.error().message);
                        } else {
                            editorShell->notifySceneSaved(
                                true, "Saved scene: " + pathToUtf8(sceneFile->filename()));
                            break;
                        }
                    } else {
                        break;
                    }
                }
                if (actions.requestExit) {
                    break;
                }
                if (auto cap = (*session)->setUiCapture(
                        actions.wantCaptureKeyboard, actions.wantCaptureMouse);
                    !cap) {
                    printError(cap.error());
                    closeAndReport(**session);
                    return 1;
                }
                if (actions.modeChanged) {
                    const auto nextMode = actions.pureViewportMode
                                              ? ar::rhi::SceneOutputMode::Direct
                                              : ar::rhi::SceneOutputMode::EditorViewport;
                    if (auto ok = (*session)->setSceneOutputMode(nextMode); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    }
                }

                if (actions.requestedExposureEV) {
                    if (auto ok = (*session)->setExposureEV(*actions.requestedExposureEV); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    }
                }
                if (actions.requestedPostProcess) {
                    if (auto ok = (*session)->setPostProcess(*actions.requestedPostProcess); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    }
                }
                if (actions.requestedLight) {
                    if (auto ok = (*session)->setDirectionalLight(*actions.requestedLight); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    } else {
                        editorShell->markSceneDirty();
                    }
                }
                if (actions.requestedViewMode) {
                    if (auto ok = (*session)->setDebugView(*actions.requestedViewMode); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    }
                }
                if (actions.requestedSkySettings) {
                    if (auto ok = (*session)->setSkySettings(*actions.requestedSkySettings); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    }
                }
                if (actions.requestedEnvironment) {
                    if (auto req = (*session)->requestEnvironment(*actions.requestedEnvironment);
                        !req) {
                        editorShell->setStatus(false, req.error().message);
                    } else {
                        editorShell->setStatus(true, "Baking environment...");
                    }
                }
                if (actions.requestedPickRay) {
                    const auto pickedId = (*session)->pickNodeByRay(
                        actions.requestedPickRay->origin, actions.requestedPickRay->direction);
                    if (pickedId) {
                        editorShell->setSelection(
                            ar::app::EditorSelection{
                                (*session)->sceneOutline().sceneGeneration, *pickedId});
                    } else {
                        editorShell->setSelection(ar::app::EditorSelection{});
                    }
                }
                if (actions.requestedTransformEdit) {
                    if (auto edited =
                            (*session)->updateNodeTransform(*actions.requestedTransformEdit);
                        !edited) {
                        if (actions.transformEditFromHistory) {
                            editorShell->notifyTransformEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->setStatus(false, edited.error().message);
                        }
                    } else if (actions.transformEditFromHistory) {
                        editorShell->notifyTransformEditResult(true, *edited);
                    }
                }
                if (actions.requestedMaterialEdit) {
                    if (auto edited =
                            (*session)->updateNodeMaterial(*actions.requestedMaterialEdit);
                        !edited) {
                        if (actions.materialEditFromHistory) {
                            editorShell->notifyMaterialEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->setStatus(false, edited.error().message);
                        }
                    } else if (actions.materialEditFromHistory) {
                        editorShell->notifyMaterialEditResult(true, *edited);
                    }
                }
                const auto executeSceneOp = [&](const ar::app::SceneOpCommandDispatch& d,
                                                const char* successLabel) {
                    using ar::app::SceneOpAction;
                    switch (d.action) {
                    case SceneOpAction::Rename:
                        if (auto ok = (*session)->renameNode(d.objectId, d.name); !ok) {
                            editorShell->notifySceneOpResult(false, {}, ok.error().message);
                        } else {
                            editorShell->notifySceneOpResult(true);
                            editorShell->setStatus(true, successLabel);
                        }
                        break;
                    case SceneOpAction::Reparent:
                        if (auto ok = (*session)->setNodeParent(
                                d.objectId, d.parentId, ar::scene::ReparentMode::KeepLocal);
                            !ok) {
                            editorShell->notifySceneOpResult(false, {}, ok.error().message);
                        } else if (auto trOk =
                                       (*session)->setNodeTransform(d.objectId, d.localTransform);
                                   !trOk) {
                            editorShell->notifySceneOpResult(false, {}, trOk.error().message);
                        } else {
                            editorShell->notifySceneOpResult(true);
                            editorShell->setStatus(true, successLabel);
                        }
                        break;
                    case SceneOpAction::RemoveSubtree:
                        if (auto ok = (*session)->removeNode(d.objectId); !ok) {
                            editorShell->notifySceneOpResult(false, {}, ok.error().message);
                        } else {
                            if (editorShell->selection().objectId == d.objectId) {
                                editorShell->setSelection(ar::app::EditorSelection{});
                            }
                            editorShell->notifySceneOpResult(true);
                            editorShell->setStatus(true, successLabel);
                        }
                        break;
                    case SceneOpAction::RestoreSubtree:
                        if (auto restored = (*session)->restoreSubtreeSnapshot(d.snapshot);
                            !restored) {
                            editorShell->notifySceneOpResult(false, {}, restored.error().message);
                        } else {
                            std::vector<std::pair<std::uint64_t, std::uint32_t>> restoredMats;
                            for (const auto& n : d.snapshot.nodes) {
                                if (const auto mat = (*session)->findNodeMaterial(n.id)) {
                                    restoredMats.emplace_back(n.id, mat->materialId);
                                }
                            }
                            editorShell->notifySceneOpResult(true, restoredMats);
                            editorShell->setSelection(
                                ar::app::EditorSelection{restored->sceneGeneration, restored->id});
                            editorShell->setStatus(true, successLabel);
                        }
                        break;
                    }
                };
                if (actions.requestUndo) {
                    const auto target = editorShell->nextUndoTarget();
                    const std::uint64_t activeGen = (*session)->sceneOutline().sceneGeneration;
                    if (!target) {
                        editorShell->setStatus(false, "Nothing to undo");
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Transform) {
                        const auto nodeSnap = (*session)->findSceneNode(target->objectId);
                        auto dispatch = editorShell->beginTransformUndo(
                            nodeSnap ? &*nodeSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto edited = (*session)->updateNodeTransform(dispatch->request);
                                   !edited) {
                            editorShell->notifyTransformEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->notifyTransformEditResult(true, *edited);
                            editorShell->setStatus(true, "Undo applied");
                        }
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Visibility) {
                        const auto nodeSnap = (*session)->findSceneNode(target->objectId);
                        auto dispatch = editorShell->beginVisibilityUndo(
                            nodeSnap ? &*nodeSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto ok = (*session)->setNodeVisibility(
                                       dispatch->objectId,
                                       dispatch->visible,
                                       dispatch->castShadows);
                                   !ok) {
                            editorShell->notifyVisibilityEditResult(false, ok.error().message);
                        } else {
                            editorShell->notifyVisibilityEditResult(true);
                            editorShell->setStatus(true, "Undo applied");
                        }
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Material) {
                        const auto targetSnap = (*session)->findNodeMaterial(target->objectId);
                        auto dispatch =
                            editorShell->beginUndo(targetSnap ? &*targetSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto edited = (*session)->updateNodeMaterial(dispatch->request);
                                   !edited) {
                            editorShell->notifyMaterialEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->notifyMaterialEditResult(true, *edited);
                            editorShell->setStatus(true, "Undo applied");
                        }
                    } else {
                        auto dispatch = editorShell->beginSceneOpUndo(activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else {
                            executeSceneOp(*dispatch, "Undo applied");
                        }
                    }
                }
                if (actions.requestRedo) {
                    const auto target = editorShell->nextRedoTarget();
                    const std::uint64_t activeGen = (*session)->sceneOutline().sceneGeneration;
                    if (!target) {
                        editorShell->setStatus(false, "Nothing to redo");
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Transform) {
                        const auto nodeSnap = (*session)->findSceneNode(target->objectId);
                        auto dispatch = editorShell->beginTransformRedo(
                            nodeSnap ? &*nodeSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto edited = (*session)->updateNodeTransform(dispatch->request);
                                   !edited) {
                            editorShell->notifyTransformEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->notifyTransformEditResult(true, *edited);
                            editorShell->setStatus(true, "Redo applied");
                        }
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Visibility) {
                        const auto nodeSnap = (*session)->findSceneNode(target->objectId);
                        auto dispatch = editorShell->beginVisibilityRedo(
                            nodeSnap ? &*nodeSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto ok = (*session)->setNodeVisibility(
                                       dispatch->objectId,
                                       dispatch->visible,
                                       dispatch->castShadows);
                                   !ok) {
                            editorShell->notifyVisibilityEditResult(false, ok.error().message);
                        } else {
                            editorShell->notifyVisibilityEditResult(true);
                            editorShell->setStatus(true, "Redo applied");
                        }
                    } else if (target->kind == ar::app::EditorCommandTargetKind::Material) {
                        const auto targetSnap = (*session)->findNodeMaterial(target->objectId);
                        auto dispatch =
                            editorShell->beginRedo(targetSnap ? &*targetSnap : nullptr, activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else if (auto edited = (*session)->updateNodeMaterial(dispatch->request);
                                   !edited) {
                            editorShell->notifyMaterialEditResult(
                                false, std::nullopt, edited.error().message);
                        } else {
                            editorShell->notifyMaterialEditResult(true, *edited);
                            editorShell->setStatus(true, "Redo applied");
                        }
                    } else {
                        auto dispatch = editorShell->beginSceneOpRedo(activeGen);
                        if (!dispatch) {
                            editorShell->setStatus(false, dispatch.error());
                        } else {
                            executeSceneOp(*dispatch, "Redo applied");
                        }
                    }
                }
                if (actions.requestedSpawnMesh) {
                    const auto& spawn = *actions.requestedSpawnMesh;
                    if (auto spawned = (*session)->spawnMeshNode(
                            spawn.assetRef, spawn.name, spawn.localTransform);
                        !spawned) {
                        ar::core::Event errEv{};
                        errEv.level = ar::core::LogLevel::Error;
                        errEv.module = "editor.assets";
                        errEv.eventId = "asset.spawn.failed";
                        errEv.message = "Failed to spawn '" + pathToUtf8(spawn.assetRef) +
                                        "': " + spawned.error().message;
                        static_cast<void>((*session)->emitDiagnostic(errEv));
                        editorShell->setStatus(false, errEv.message);
                    } else {
                        if (auto snap = (*session)->captureSubtreeSnapshot(spawned->id)) {
                            editorShell->recordCreateSubtreeCommand(
                                ar::app::CreateSubtreeCommand{
                                    spawned->sceneGeneration, spawned->id, std::move(*snap)});
                        } else {
                            editorShell->markSceneDirty();
                        }
                        editorShell->setSelection(
                            ar::app::EditorSelection{spawned->sceneGeneration, spawned->id});
                        editorShell->setStatus(true, "Spawned: " + spawned->name);
                    }
                }
                if (actions.requestedNodeRename) {
                    const auto& req = *actions.requestedNodeRename;
                    const auto beforeNode = (*session)->findSceneNode(req.objectId);
                    if (auto renamed = (*session)->renameNode(req.objectId, req.name); !renamed) {
                        editorShell->setStatus(false, renamed.error().message);
                    } else {
                        if (beforeNode) {
                            editorShell->recordRenameCommand(
                                ar::app::RenameNodeCommand{
                                    renamed->sceneGeneration,
                                    renamed->id,
                                    beforeNode->name,
                                    renamed->name});
                        } else {
                            editorShell->markSceneDirty();
                        }
                        editorShell->setStatus(
                            true,
                            "Renamed #" + std::to_string(renamed->id) + " -> " +
                                (renamed->name.empty() ? "(unnamed)" : renamed->name));
                    }
                }
                if (actions.requestedDuplicateNode) {
                    if (auto dup = (*session)->duplicateNode(*actions.requestedDuplicateNode);
                        !dup) {
                        editorShell->setStatus(false, dup.error().message);
                    } else {
                        if (auto snap = (*session)->captureSubtreeSnapshot(dup->id)) {
                            editorShell->recordCreateSubtreeCommand(
                                ar::app::CreateSubtreeCommand{
                                    dup->sceneGeneration, dup->id, std::move(*snap)});
                        } else {
                            editorShell->markSceneDirty();
                        }
                        editorShell->setSelection(
                            ar::app::EditorSelection{dup->sceneGeneration, dup->id});
                        editorShell->setStatus(true, "Duplicated: " + dup->name);
                    }
                }
                if (actions.requestedDeleteNode) {
                    const std::uint64_t targetId = *actions.requestedDeleteNode;
                    const auto beforeSnap = (*session)->captureSubtreeSnapshot(targetId);
                    if (auto removed = (*session)->removeNode(targetId); !removed) {
                        editorShell->setStatus(false, removed.error().message);
                    } else {
                        if (beforeSnap) {
                            editorShell->recordDeleteSubtreeCommand(
                                ar::app::DeleteSubtreeCommand{
                                    beforeSnap->sceneGeneration, targetId, *beforeSnap});
                        } else {
                            editorShell->markSceneDirty();
                        }
                        if (editorShell->selection().objectId == targetId) {
                            editorShell->setSelection(ar::app::EditorSelection{});
                        }
                        editorShell->setStatus(true, "Deleted node #" + std::to_string(targetId));
                    }
                }
                if (actions.requestedNodeReparent) {
                    const auto& req = *actions.requestedNodeReparent;
                    const auto beforeNode = (*session)->findSceneNode(req.objectId);
                    if (auto ok = (*session)->setNodeParent(
                            req.objectId, req.newParentId, ar::scene::ReparentMode::KeepWorld);
                        !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    } else {
                        const auto afterNode = (*session)->findSceneNode(req.objectId);
                        if (beforeNode && afterNode) {
                            editorShell->recordReparentCommand(
                                ar::app::ReparentNodeCommand{
                                    afterNode->sceneGeneration,
                                    req.objectId,
                                    beforeNode->parentId,
                                    ar::scene::Transform{
                                        beforeNode->position,
                                        beforeNode->rotation,
                                        beforeNode->scale},
                                    afterNode->parentId,
                                    ar::scene::Transform{
                                        afterNode->position,
                                        afterNode->rotation,
                                        afterNode->scale}});
                        } else {
                            editorShell->markSceneDirty();
                        }
                        editorShell->setStatus(
                            true,
                            req.newParentId == ar::scene::kNoParent
                                ? ("Moved #" + std::to_string(req.objectId) + " to Root")
                                : ("Reparented #" + std::to_string(req.objectId) + " -> #" +
                                   std::to_string(req.newParentId)));
                    }
                }
                if (actions.requestedFocusNode) {
                    if (const auto targetNode =
                            (*session)->findSceneNode(*actions.requestedFocusNode)) {
                        ar::render::StaticCamera cam =
                            (*session)->activeCamera().value_or(freeCamera->camera());
                        const auto& q = cam.orientation; // (x, y, z, w)
                        // Rotate local -Z forward vector by quaternion q.
                        const float fx = -2.F * (q[0] * q[2] + q[3] * q[1]);
                        const float fy = -2.F * (q[1] * q[2] - q[3] * q[0]);
                        const float fz = -(1.F - 2.F * (q[0] * q[0] + q[1] * q[1]));
                        constexpr float kFocusDistance = 3.2F;
                        cam.position = {
                            targetNode->worldMatrix[12] - fx * kFocusDistance,
                            targetNode->worldMatrix[13] - fy * kFocusDistance,
                            targetNode->worldMatrix[14] - fz * kFocusDistance};
                        static_cast<void>(freeCamera->reset(cam));
                        static_cast<void>((*session)->setCamera(cam));
                        editorShell->setStatus(true, "Focused #" + std::to_string(targetNode->id));
                    }
                }
                if (actions.requestImportAssetsDir && sceneFile && !sceneFile->empty()) {
                    const std::filesystem::path assetRoot = sceneFile->parent_path() / "assets";
                    const auto picked = ar::app::pickAssetFilesNative();
                    if (!picked.empty()) {
                        const auto imported = ar::app::importAssetFiles(
                            picked, assetRoot, *actions.requestImportAssetsDir);
                        if (imported.anyImported()) {
                            editorShell->refreshContentBrowser(
                                imported.importedRelativePaths.front());
                        } else {
                            editorShell->refreshContentBrowser();
                        }
                        const auto outcome = imported.outcome();
                        const std::string summary = imported.summaryMessage();
                        if (outcome != ar::app::AssetImportOutcome::Succeeded) {
                            ar::core::Event ev{};
                            ev.level = (outcome == ar::app::AssetImportOutcome::Partial)
                                           ? ar::core::LogLevel::Warning
                                           : ar::core::LogLevel::Error;
                            ev.module = "editor.assets";
                            ev.eventId = (outcome == ar::app::AssetImportOutcome::Partial)
                                             ? "asset.import.partial"
                                             : "asset.import.failed";
                            ev.message = summary;
                            if (!imported.errors.empty()) {
                                ev.message += " (" + imported.errors.front() + ")";
                            }
                            static_cast<void>((*session)->emitDiagnostic(ev));
                        }
                        editorShell->setStatus(
                            outcome == ar::app::AssetImportOutcome::Succeeded, summary);
                    }
                }
                if (actions.requestSaveScene && !sceneFile->empty()) {
                    static_cast<void>(editorShell->commitActiveMaterialPreview());
                    static_cast<void>(editorShell->commitActiveTransformPreview());
                    if (auto saved = (*session)->saveStaticScene(*sceneFile); !saved) {
                        editorShell->notifySceneSaved(false, saved.error().message);
                    } else {
                        editorShell->notifySceneSaved(
                            true, "Saved scene: " + pathToUtf8(sceneFile->filename()));
                    }
                }
                if (actions.requestedNodeVisibility) {
                    const auto& vis = *actions.requestedNodeVisibility;
                    if (auto ok = (*session)->setNodeVisibility(
                            vis.objectId, vis.visible, vis.castShadows);
                        !ok) {
                        if (actions.visibilityEditFromHistory) {
                            editorShell->notifyVisibilityEditResult(false, ok.error().message);
                        } else {
                            editorShell->setStatus(false, ok.error().message);
                        }
                    } else if (actions.visibilityEditFromHistory) {
                        editorShell->notifyVisibilityEditResult(true);
                    }
                }
                if (actions.requestResetCamera && initialSceneCamera) {
                    if (auto reset = freeCamera->reset(*initialSceneCamera); !reset) {
                        editorShell->setStatus(false, reset.error().message);
                    } else if (auto ok = (*session)->setCamera(freeCamera->camera()); !ok) {
                        editorShell->setStatus(false, ok.error().message);
                    } else {
                        editorShell->setStatus(true, "Camera reset");
                    }
                }
                if (actions.requestSavePreset) {
                    std::error_code dirErr;
                    std::filesystem::create_directories(
                        actions.requestSavePreset->parent_path(), dirErr);
                    auto captured = (*session)->captureObservationSettings("interactive", sceneRef);
                    if (!captured) {
                        editorShell->setStatus(false, captured.error().message);
                    } else if (auto saved = ar::runtime::saveObservationSettings(
                                   *actions.requestSavePreset, *captured);
                               !saved) {
                        editorShell->setStatus(false, saved.error().message);
                    } else {
                        editorShell->setStatus(
                            true, "Saved: " + pathToUtf8(actions.requestSavePreset->filename()));
                    }
                }
                if (actions.requestLoadPreset) {
                    std::filesystem::path loadTarget = *actions.requestLoadPreset;
                    std::error_code probeErr;
                    if (!std::filesystem::is_regular_file(loadTarget, probeErr)) {
                        const std::filesystem::path bundled =
                            paths->presets / loadTarget.filename();
                        probeErr.clear();
                        if (std::filesystem::is_regular_file(bundled, probeErr)) {
                            loadTarget = bundled;
                        }
                    }
                    auto loaded = ar::runtime::loadObservationSettings(loadTarget, sceneRef);
                    if (!loaded) {
                        editorShell->setStatus(false, loaded.error().message);
                    } else if (auto applied = (*session)->applyObservationSettings(*loaded);
                               !applied) {
                        editorShell->setStatus(false, applied.error().message);
                    } else {
                        static_cast<void>(freeCamera->reset(loaded->camera));
                        editorShell->setStatus(
                            true, "Loaded: " + pathToUtf8(loadTarget.filename()));
                    }
                }

                const auto input = (*session)->sampleCameraInput();
                if (!input) {
                    printError(input.error());
                    closeAndReport(**session);
                    return 1;
                }
                if (input->escapePressed && !actions.escapeConsumed) {
                    break;
                }
                if (actions.desiredCursorMode != cursorMode) {
                    if (auto changed = (*session)->setCursorMode(actions.desiredCursorMode);
                        !changed) {
                        printError(changed.error());
                        closeAndReport(**session);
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
                    closeAndReport(**session);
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

        // Apply panel-driven viewport resize AFTER presentFrame so the current frame's Overlay
        // draw commands always reference the viewport generation that was active during tick().
        if (nextViewportRequest) {
            const auto currentVp = (*session)->viewportSnapshot();
            const bool wantActive =
                nextViewportRequest->width > 0u && nextViewportRequest->height > 0u;
            const bool needsConfigure =
                (wantActive != currentVp.available) ||
                (wantActive && (currentVp.width != nextViewportRequest->width ||
                                currentVp.height != nextViewportRequest->height));
            if (needsConfigure) {
                if (auto configured = (*session)->configureViewport(*nextViewportRequest);
                    !configured && editorShell) {
                    editorShell->setStatus(false, configured.error().message);
                }
            }
        }

        // Pump thumbnail generation, refresh invalidation, and LRU eviction AFTER presentFrame so
        // the frame's OverlayDrawList never references a texture id unregistered mid-frame.
        if (editorShell) {
            static_cast<void>(editorShell->pumpThumbnails(
                [&](const ar::rhi::OverlayTextureDesc& desc) {
                    return (*session)->registerOverlayTexture(desc);
                },
                [&](ar::rhi::OverlayTextureId id) {
                    return (*session)->unregisterOverlayTexture(id);
                }));
        }
    }

    if (cursorMode != ar::platform::CursorMode::Normal) {
        (void)(*session)->setCursorMode(ar::platform::CursorMode::Normal);
    }
    if (editorShell) {
        editorShell->shutdownThumbnails(
            [&](ar::rhi::OverlayTextureId id) { return (*session)->unregisterOverlayTexture(id); });
        editorShell->saveStateNow();
    }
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
