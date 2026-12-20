#include "runtime/PresentationTypes.h"
#include "editor/app/EditorApp.h"
#include "editor/EditorShell.h"
#include "editor/AssetFileImport.h"
#include "editor/core/ViewportNavigation.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "runtime/ObservationSettings.h"
#include "runtime/RuntimeSession.h"

#include <cstdio>

namespace {
std::string pathToUtf8(const std::filesystem::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

struct DevShaderBuildResult {
    bool attempted = false;
    bool succeeded = true;
    std::string errorSummary;
};

DevShaderBuildResult tryBuildDevShaders() {
    DevShaderBuildResult out{};
#if defined(_WIN32) && defined(AR_DEV_SHADER_BUILD_SCRIPT)
    const std::filesystem::path scriptPath(AR_DEV_SHADER_BUILD_SCRIPT);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(scriptPath, ec) || ec) {
        return out;
    }
    out.attempted = true;
    // Windows cmd.exe strips outer quotes when a quoted path contains spaces, so wrap with "".
    const std::string cmd = "\"\"" + pathToUtf8(scriptPath) + "\"\" 2>&1";
    FILE* pipe = _popen(cmd.c_str(), "r");
    if (pipe == nullptr) {
        out.succeeded = false;
        out.errorSummary = "failed to launch dev shader compiler";
        return out;
    }
    std::string output;
    char buf[512]{};
    while (std::fgets(buf, static_cast<int>(sizeof(buf)), pipe) != nullptr) {
        output.append(buf);
    }
    const int exitCode = _pclose(pipe);
    if (exitCode != 0) {
        out.succeeded = false;
        std::size_t pos = output.find("error");
        if (pos == std::string::npos) {
            pos = output.find("failed");
        }
        if (pos != std::string::npos) {
            const std::size_t lineStart = output.rfind('\n', pos);
            const std::size_t start = (lineStart == std::string::npos) ? 0u : (lineStart + 1u);
            const std::size_t lineEnd = output.find('\n', pos);
            out.errorSummary =
                output.substr(start, lineEnd == std::string::npos ? 200u : (lineEnd - start));
        } else if (!output.empty()) {
            out.errorSummary = output.substr(0u, 200u);
        } else {
            out.errorSummary = "shader build exited with code " + std::to_string(exitCode);
        }
    }
#endif
    return out;
}
} // namespace
std::expected<bool, ar::core::Error> ar::app::EditorApp::processActions(
    runtime::RuntimeSession& session,
    EditorShell& shell,
    RenderConfigStore& renderConfig,
    render::FreeCameraController& camera,
    const EditorFrameActions& actions,
    const DocumentService& document,
    const std::filesystem::path& assetRoot,
    const std::filesystem::path& bundledPresets,
    const std::string& sceneRef,
    const std::optional<render::StaticCamera>& initialSceneCamera) {
    const auto& sceneFile = document.path();
    auto& cmdBackend = session.sceneEdits();
    if (actions.requestExit) {
        return true;
    }
    if (auto cap = session.setUiCapture(actions.wantCaptureKeyboard, actions.wantCaptureMouse);
        !cap) {
        return std::unexpected(cap.error());
    }
    if (actions.modeChanged) {
        const auto nextMode = actions.pureViewportMode
                                  ? ar::runtime::SceneOutputMode::Direct
                                  : ar::runtime::SceneOutputMode::EditorViewport;
        if (auto ok = session.setSceneOutputMode(nextMode); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }

    if (actions.requestedExposureEV) {
        if (auto ok = session.setExposureEV(*actions.requestedExposureEV); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    if (actions.requestedPostProcess) {
        const auto currentPp = session.activePostProcess();
        auto staged = renderConfig.stagePostProcessEdit(currentPp, *actions.requestedPostProcess);
        if (!staged) {
            shell.setStatus(false, staged.error());
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            if (auto ok = session.setPostProcess(staged->candidate); !ok) {
                shell.setStatus(false, ok.error().message);
            } else {
                renderConfig.commitStagedEdit(*staged);
            }
        }
    }
    if (actions.requestResetRenderKeyToInherited) {
        const auto currentPp = session.activePostProcess();
        auto staged = renderConfig.stageClearUserOverride(
            *actions.requestResetRenderKeyToInherited, currentPp);
        if (!staged) {
            shell.setStatus(false, staged.error());
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            if (auto ok = session.setPostProcess(staged->candidate); !ok) {
                shell.setStatus(false, ok.error().message);
            } else {
                renderConfig.commitStagedEdit(*staged);
                shell.setStatus(
                    true,
                    "Cleared user override for " + *actions.requestResetRenderKeyToInherited +
                        " (save render config to persist).");
            }
        }
    }
    if (actions.requestResetRenderKeyToFactory) {
        const auto currentPp = session.activePostProcess();
        auto staged =
            renderConfig.stageResetToFactory(*actions.requestResetRenderKeyToFactory, currentPp);
        if (!staged) {
            shell.setStatus(false, staged.error());
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            if (auto ok = session.setPostProcess(staged->candidate); !ok) {
                shell.setStatus(false, ok.error().message);
            } else {
                renderConfig.commitStagedEdit(*staged);
                shell.setStatus(
                    true,
                    "Reset " + *actions.requestResetRenderKeyToFactory +
                        " to factory default (save render config to persist).");
            }
        }
    }
    if (actions.requestSaveRenderConfig) {
        if (auto saved = renderConfig.saveUserIni(); !saved) {
            shell.setStatus(false, saved.error());
        } else {
            shell.setStatus(true, "Saved user render config (user.ini).");
        }
    }
    if (actions.requestExportDefaultConfig) {
        if (auto exported = renderConfig.exportDefaultIni(); !exported) {
            shell.setStatus(false, exported.error());
        } else {
            shell.setStatus(true, "Exported factory reference (default.ini).");
        }
    }
    if (actions.requestedTransparencyMode) {
        if (auto ok = session.setTransparencyMode(*actions.requestedTransparencyMode); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    if (actions.requestedLight) {
        const std::uint64_t activeGen = session.sceneOutline().sceneGeneration;
        const std::uint64_t revBefore = session.sceneContentRevision();
        if (auto ok = session.setDirectionalLight(*actions.requestedLight); !ok) {
            shell.setStatus(false, ok.error().message);
            shell.commands().recordExternalEditFailure(activeGen, ok.error().message);
        } else if (session.hasActiveStaticScene() && session.sceneContentRevision() != revBefore) {
            shell.markSceneDirty();
        }
    }
    if (actions.requestedViewMode) {
        if (auto ok = session.setDebugView(*actions.requestedViewMode); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    if (actions.requestReloadShaders) {
        const DevShaderBuildResult buildRes = tryBuildDevShaders();
        if (buildRes.attempted && !buildRes.succeeded) {
            ar::core::Event errEv{};
            errEv.level = ar::core::LogLevel::Error;
            errEv.module = "editor.shaders";
            errEv.eventId = "shader.build.failed";
            errEv.message = buildRes.errorSummary;
            static_cast<void>(session.emitDiagnostic(errEv));
            shell.setStatus(false, "Shader compile failed: " + buildRes.errorSummary);
        } else if (auto res = session.reloadChangedShaders(); !res) {
            shell.setStatus(false, res.error().message);
        } else if (!res->errors.empty()) {
            shell.setStatus(
                false,
                "Shader reload failed (" + std::to_string(res->errors.size()) +
                    "): " + res->errors.front());
        } else if (res->reloadedCount == 0u) {
            shell.setStatus(
                true, "Shaders up to date (" + std::to_string(res->checkedCount) + " checked)");
        } else {
            shell.setStatus(
                true,
                "Reloaded " + std::to_string(res->reloadedCount) + " shader(s), " +
                    std::to_string(res->rebuiltPipelines) + " PSO(s): " + res->reloadedIds.front());
        }
    }
    if (actions.requestedSkySettings) {
        if (auto ok = session.setSkySettings(*actions.requestedSkySettings); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    if (actions.requestedEnvironment) {
        if (auto req = session.requestEnvironment(*actions.requestedEnvironment); !req) {
            shell.setStatus(false, req.error().message);
        } else {
            shell.setStatus(true, "Baking environment...");
        }
    }
    if (actions.requestedPickRay) {
        const auto pickedId = session.pickNodeByRay(
            actions.requestedPickRay->origin, actions.requestedPickRay->direction);
        if (pickedId) {
            shell.setSelection(
                ar::app::EditorSelection{session.sceneOutline().sceneGeneration, *pickedId});
        } else {
            shell.setSelection(ar::app::EditorSelection{});
        }
    }
    ar::app::enqueueSceneNodeActions(
        shell.commands(), session.sceneOutline().sceneGeneration, actions);
    const bool wantsSave = actions.requestSaveScene || actions.requestSaveAndExit;
    // One mutation point after all panels consumed their immutable frame snapshots.
    // When saving with an active preview and no pending async import, resolve preview commit
    // inside this single flush so the receipt captures the final commit state in one pass.
    const ar::app::FrameEditReceipt editReceipt = shell.flushCommands(
        cmdBackend, {.commitActivePreview = wantsSave && !shell.commands().hasPendingCommands()});

    if (actions.requestedFocusNode) {
        const auto focused = ar::app::focusSceneNode(
            cmdBackend,
            session.activeCamera(),
            camera,
            ar::app::FocusNodeRequest{.targetNodeId = *actions.requestedFocusNode},
            [&](const ar::render::StaticCamera& nextCam) { return session.setCamera(nextCam); });
        if (!focused) {
            shell.setStatus(false, focused.error().message);
        } else {
            shell.setStatus(true, "Focused #" + std::to_string(focused->nodeId));
        }
    }
    if (actions.requestImportAssetsDir && !sceneFile.empty()) {
        // Import into the configured root, which need not be adjacent to the scene.
        const auto picked = ar::app::pickAssetFilesNative();
        if (!picked.empty()) {
            const auto imported =
                ar::app::importAssetFiles(picked, assetRoot, *actions.requestImportAssetsDir);
            if (imported.anyImported()) {
                shell.refreshContentBrowser(imported.importedRelativePaths.front());
            } else {
                shell.refreshContentBrowser();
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
                static_cast<void>(session.emitDiagnostic(ev));
            }
            shell.setStatus(outcome == ar::app::AssetImportOutcome::Succeeded, summary);
        }
    }
    if (wantsSave) {
        auto selection = shell.selection();
        CommandEnv env{cmdBackend, selection, {}};
        auto saved = document.save(
            shell.commands(), env, editReceipt, [&](const std::filesystem::path& path) {
                return session.saveStaticScene(path);
            });
        shell.setSelection(selection);
        if (!saved) {
            shell.setStatus(false, saved.error().message);
        } else {
            shell.setStatus(true, "Saved scene: " + pathToUtf8(sceneFile.filename()));
            if (actions.requestSaveAndExit) {
                return true;
            }
        }
    }
    if (actions.requestResetCamera && initialSceneCamera) {
        const auto reset = ar::app::applyCameraTransaction(
            camera, *initialSceneCamera, [&](const ar::render::StaticCamera& nextCam) {
                return session.setCamera(nextCam);
            });
        if (!reset) {
            shell.setStatus(false, reset.error().message);
        } else {
            shell.setStatus(true, "Camera reset");
        }
    }
    if (actions.requestSavePreset) {
        std::error_code dirErr;
        std::filesystem::create_directories(actions.requestSavePreset->parent_path(), dirErr);
        auto captured = session.captureObservationSettings("interactive", sceneRef);
        if (!captured) {
            shell.setStatus(false, captured.error().message);
        } else if (auto saved =
                       ar::runtime::saveObservationSettings(*actions.requestSavePreset, *captured);
                   !saved) {
            shell.setStatus(false, saved.error().message);
        } else {
            shell.setStatus(true, "Saved: " + pathToUtf8(actions.requestSavePreset->filename()));
        }
    }
    if (actions.requestLoadPreset) {
        std::filesystem::path loadTarget = *actions.requestLoadPreset;
        std::error_code probeErr;
        if (!std::filesystem::is_regular_file(loadTarget, probeErr)) {
            const std::filesystem::path bundled = bundledPresets / loadTarget.filename();
            probeErr.clear();
            if (std::filesystem::is_regular_file(bundled, probeErr)) {
                loadTarget = bundled;
            }
        }
        auto loaded = ar::runtime::loadObservationSettings(loadTarget, sceneRef);
        if (!loaded) {
            shell.setStatus(false, loaded.error().message);
        } else {
            const std::uint64_t revBefore = session.sceneContentRevision();
            if (auto applied = session.applyObservationSettings(*loaded); !applied) {
                shell.setStatus(false, applied.error().message);
            } else {
                if (session.hasActiveStaticScene() && session.sceneContentRevision() != revBefore) {
                    shell.markSceneDirty();
                }
                if (auto camReset = camera.reset(loaded->camera); !camReset) {
                    shell.setStatus(false, camReset.error().message);
                } else {
                    shell.setStatus(true, "Loaded: " + pathToUtf8(loadTarget.filename()));
                }
            }
        }
    }

    return false;
}
