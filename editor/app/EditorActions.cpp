#include "editor/app/EditorActions.h"

#include <cstdio>

#include "editor/AssetFileImport.h"
#include "editor/EditorShell.h"
#include "editor/app/config/RenderConfig.h"
#include "editor/core/DocumentService.h"
#include "editor/core/ViewportNavigation.h"
#include "editor/core/commands/SceneNodeCommands.h"
#include "render/scene/FreeCameraController.h"
#include "runtime/ObservationSettings.h"
#include "runtime/PresentationTypes.h"
#include "runtime/RuntimeSession.h"

namespace ar::app {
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

void applyRenderSettingsActions(
    runtime::RuntimeSession& session,
    EditorShell& shell,
    RenderConfigStore& renderConfig,
    const EditorFrameActions& actions) {
    if (actions.modeChanged) {
        const auto nextMode = actions.pureViewportMode ? runtime::SceneOutputMode::Direct
                                                       : runtime::SceneOutputMode::EditorViewport;
        if (auto ok = session.setSceneOutputMode(nextMode); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    if (actions.requestedExposureEV) {
        if (auto ok = session.setExposureEV(*actions.requestedExposureEV); !ok) {
            shell.setStatus(false, ok.error().message);
        }
    }
    // Helper: auto-return to Lit if disabling or zeroing an effect invalidated an active debug
    // view.
    const auto sanitizeInactiveDebugViews = [&]() {
        auto curPp = session.activePostProcess();
        const auto curShadow = session.activeShadowSettings();
        const auto curLight = session.activeDirectionalLight();
        bool ppSanitized = false;
        std::string fallbackReason;
        if (!curPp.gtao.active() && curPp.gtao.resolvedDebugView() != render::GtaoDebugView::None) {
            curPp.gtao.debugView = render::GtaoDebugView::None;
            curPp.gtao.debugVisualize = false;
            curPp.gtao.debugRaw = false;
            ppSanitized = true;
            fallbackReason = "Returned to Lit: GTAO is inactive (disabled or strength = 0).";
        } else if (
            !curPp.gtao.temporalEnabled &&
            (curPp.gtao.debugView == render::GtaoDebugView::TemporalAo ||
             curPp.gtao.debugView == render::GtaoDebugView::HistoryWeight ||
             curPp.gtao.debugView == render::GtaoDebugView::RejectReason)) {
            curPp.gtao.debugView = render::GtaoDebugView::None;
            curPp.gtao.debugVisualize = false;
            curPp.gtao.debugRaw = false;
            ppSanitized = true;
            fallbackReason = "Returned to Lit: Temporal GTAO accumulation was disabled.";
        }
        if (!curPp.usesTaa() && curPp.taa.debugView != render::TaaDebugView::None) {
            curPp.taa.debugView = render::TaaDebugView::None;
            ppSanitized = true;
            fallbackReason = "Returned to Lit: Anti-Aliasing switched away from TAA.";
        }
        if (!curPp.sharpen.active() && curPp.sharpen.debugView != render::SharpenDebugView::None) {
            curPp.sharpen.debugView = render::SharpenDebugView::None;
            ppSanitized = true;
            fallbackReason = "Returned to Lit: Adaptive Sharpen was disabled.";
        }
        if (ppSanitized) {
            if (auto ok = session.setPostProcess(curPp); ok) {
                shell.setStatus(true, fallbackReason);
            }
        }
        const bool shadowsInactive = !session.shadowsAvailable() ||
                                     curShadow.mode == render::DirectionalShadowMode::Off ||
                                     (curLight.has_value() && !curLight->castShadows);
        if (session.activeDebugView() == runtime::DebugViewMode::ShadowDepth && shadowsInactive) {
            if (auto ok = session.setDebugView(runtime::DebugViewMode::Final); ok) {
                shell.setStatus(true, "Returned to Lit: Directional shadows were disabled.");
            }
        }
        const bool needCleanSdsmDebug = curShadow.debugView != render::ShadowDebugView::None &&
                                        (!curShadow.usesAdaptiveRange() || shadowsInactive);
        const bool needCleanCascadeTint =
            curShadow.visualizeCascades &&
            (curShadow.mode != render::DirectionalShadowMode::Csm || shadowsInactive);
        if (needCleanSdsmDebug || needCleanCascadeTint) {
            auto cleanedShadow = curShadow;
            if (needCleanSdsmDebug) {
                cleanedShadow.debugView = render::ShadowDebugView::None;
            }
            if (needCleanCascadeTint) {
                cleanedShadow.visualizeCascades = false;
            }
            if (auto ok = session.setShadowSettings(cleanedShadow); ok) {
                if (needCleanSdsmDebug) {
                    shell.setStatus(true, "Returned to Lit: Adaptive Range CSM is inactive.");
                }
            }
        }
    };

    // Atomic cross-domain render/debug update:
    // Phase 1 validates all RenderConfig candidates BEFORE mutating any runtime state.
    // Phase 2 applies domains to runtime; if any fails, rollback restores ALL domains in
    // dependency order (including implicit side effects such as Shadow Off clearing ShadowDepth).
    const auto prevPp = session.activePostProcess();
    const auto prevShadow = session.activeShadowSettings();
    const auto prevHzb = session.activeHzbSettings();
    const auto prevViewMode = session.activeDebugView();

    std::optional<StagedRenderConfigEdit> stagedPp;
    std::optional<StagedRenderConfigEdit> stagedShadow;
    std::optional<StagedRenderConfigEdit> stagedHzb;
    bool batchFailed = false;

    if (actions.requestedPostProcess) {
        auto staged = renderConfig.stagePostProcessEdit(prevPp, *actions.requestedPostProcess);
        if (!staged) {
            shell.setStatus(false, staged.error());
            batchFailed = true;
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            stagedPp = std::move(*staged);
        }
    }
    if (!batchFailed && actions.requestedShadowSettings) {
        auto staged = renderConfig.stageShadowEdit(prevShadow, *actions.requestedShadowSettings);
        if (!staged) {
            shell.setStatus(false, staged.error());
            batchFailed = true;
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            stagedShadow = std::move(*staged);
        }
    }
    if (!batchFailed && actions.requestedHzbSettings) {
        auto staged = renderConfig.stageHzbEdit(prevHzb, *actions.requestedHzbSettings);
        if (!staged) {
            shell.setStatus(false, staged.error());
            batchFailed = true;
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            stagedHzb = std::move(*staged);
        }
    }

    bool appliedPp = false;
    bool appliedShadow = false;
    bool appliedHzb = false;

    const auto rollbackRenderBatch = [&]() {
        bool rollbackOk = true;
        // Restore prerequisite domains BEFORE restoring debug view so side-effected views
        // (e.g., ShadowDepth cleared by ShadowMode::Off) can be cleanly restored.
        if (appliedPp) {
            rollbackOk = session.setPostProcess(prevPp).has_value() && rollbackOk;
        }
        if (appliedShadow) {
            rollbackOk = session.setShadowSettings(prevShadow).has_value() && rollbackOk;
        }
        if (appliedHzb) {
            rollbackOk = session.setHzbSettings(prevHzb).has_value() && rollbackOk;
        }
        if (session.activeDebugView() != prevViewMode) {
            rollbackOk = session.setDebugView(prevViewMode).has_value() && rollbackOk;
        }
        if (!rollbackOk) {
            shell.setStatus(
                false, "Render batch failed and one or more settings failed to roll back.");
        }
    };

    if (!batchFailed && stagedPp) {
        if (auto ok = session.setPostProcess(stagedPp->candidate); !ok) {
            shell.setStatus(false, ok.error().message);
            batchFailed = true;
        } else {
            appliedPp = true;
        }
    }
    if (!batchFailed && stagedShadow) {
        if (auto ok = session.setShadowSettings(stagedShadow->candidateShadow); !ok) {
            shell.setStatus(false, ok.error().message);
            batchFailed = true;
        } else {
            appliedShadow = true;
        }
    }
    if (!batchFailed && stagedHzb) {
        if (auto ok = session.setHzbSettings(stagedHzb->candidateHzb); !ok) {
            shell.setStatus(false, ok.error().message);
            batchFailed = true;
        } else {
            appliedHzb = true;
        }
    }
    if (!batchFailed && actions.requestedViewMode) {
        if (auto ok = session.setDebugView(*actions.requestedViewMode); !ok) {
            shell.setStatus(false, ok.error().message);
            batchFailed = true;
        }
    }

    if (batchFailed) {
        rollbackRenderBatch();
    } else {
        if (stagedPp) {
            renderConfig.commitStagedEdit(*stagedPp);
        }
        if (stagedShadow) {
            renderConfig.commitStagedEdit(*stagedShadow);
        }
        if (stagedHzb) {
            renderConfig.commitStagedEdit(*stagedHzb);
        }
        sanitizeInactiveDebugViews();
    }
    if (actions.requestResetRenderKeyToInherited) {
        const auto currentPp = session.activePostProcess();
        const auto currentShadow = session.activeShadowSettings();
        const auto currentHzb = session.activeHzbSettings();
        auto staged = renderConfig.stageClearUserOverride(
            *actions.requestResetRenderKeyToInherited, currentPp, currentShadow, currentHzb);
        if (!staged) {
            shell.setStatus(false, staged.error());
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            std::expected<void, core::Error> ok{};
            if (staged->affectsShadow) {
                ok = session.setShadowSettings(staged->candidateShadow);
            } else if (staged->affectsHzb) {
                ok = session.setHzbSettings(staged->candidateHzb);
            } else {
                ok = session.setPostProcess(staged->candidate);
            }
            if (!ok) {
                shell.setStatus(false, ok.error().message);
            } else {
                renderConfig.commitStagedEdit(*staged);
                shell.setStatus(
                    true,
                    "Cleared user override for " + *actions.requestResetRenderKeyToInherited +
                        " (save render config to persist).");
                sanitizeInactiveDebugViews();
            }
        }
    }
    if (actions.requestResetRenderKeyToFactory) {
        const auto currentPp = session.activePostProcess();
        const auto currentShadow = session.activeShadowSettings();
        const auto currentHzb = session.activeHzbSettings();
        auto staged = renderConfig.stageResetToFactory(
            *actions.requestResetRenderKeyToFactory, currentPp, currentShadow, currentHzb);
        if (!staged) {
            shell.setStatus(false, staged.error());
        } else if (staged->anyEffectiveValueChange || staged->anySourceChange) {
            std::expected<void, core::Error> ok{};
            if (staged->affectsShadow) {
                ok = session.setShadowSettings(staged->candidateShadow);
            } else if (staged->affectsHzb) {
                ok = session.setHzbSettings(staged->candidateHzb);
            } else {
                ok = session.setPostProcess(staged->candidate);
            }
            if (!ok) {
                shell.setStatus(false, ok.error().message);
            } else {
                renderConfig.commitStagedEdit(*staged);
                shell.setStatus(
                    true,
                    "Reset " + *actions.requestResetRenderKeyToFactory +
                        " to factory default (save render config to persist).");
                sanitizeInactiveDebugViews();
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
}

void applyDeveloperActions(
    runtime::RuntimeSession& session, EditorShell& shell, const EditorFrameActions& actions) {
    if (!actions.requestReloadShaders) {
        return;
    }
    const DevShaderBuildResult buildRes = tryBuildDevShaders();
    if (buildRes.attempted && !buildRes.succeeded) {
        core::Event errEv{};
        errEv.level = core::LogLevel::Error;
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

FrameEditReceipt applySceneActions(
    runtime::RuntimeSession& session, EditorShell& shell, const EditorFrameActions& actions) {
    if (actions.requestedPickRay) {
        const auto pickedId = session.pickNodeByRay(
            actions.requestedPickRay->origin, actions.requestedPickRay->direction);
        if (pickedId) {
            shell.setSelection(EditorSelection{session.sceneOutline().sceneGeneration, *pickedId});
        } else {
            shell.setSelection(EditorSelection{});
        }
    }
    enqueueSceneNodeActions(shell.commands(), session.sceneOutline().sceneGeneration, actions);
    const bool wantsSave = actions.requestSaveScene || actions.requestSaveAndExit;
    // One mutation point after all panels consumed their immutable frame snapshots.
    // All persistent scene edits (transform, material, node, local light, directional light)
    // converge here into a single FrameEditReceipt before DocumentService::save().
    return shell.flushCommands(
        session.sceneEdits(),
        {.commitActivePreview = wantsSave && !shell.commands().hasPendingCommands()});
}

EditorActionOutcome applyDocumentActions(
    runtime::RuntimeSession& session,
    EditorShell& shell,
    const DocumentService& document,
    const FrameEditReceipt& editReceipt,
    const EditorFrameActions& actions,
    const std::filesystem::path& assetRoot) {
    const auto& sceneFile = document.path();
    if (actions.requestImportAssetsDir && !sceneFile.empty()) {
        // Import into the configured root, which need not be adjacent to the scene.
        const auto picked = pickAssetFilesNative();
        if (!picked.empty()) {
            const auto imported =
                importAssetFiles(picked, assetRoot, *actions.requestImportAssetsDir);
            if (imported.anyImported()) {
                shell.refreshContentBrowser(imported.importedRelativePaths.front());
            } else {
                shell.refreshContentBrowser();
            }
            const auto outcome = imported.outcome();
            const std::string summary = imported.summaryMessage();
            if (outcome != AssetImportOutcome::Succeeded) {
                core::Event ev{};
                ev.level = (outcome == AssetImportOutcome::Partial) ? core::LogLevel::Warning
                                                                    : core::LogLevel::Error;
                ev.module = "editor.assets";
                ev.eventId = (outcome == AssetImportOutcome::Partial) ? "asset.import.partial"
                                                                      : "asset.import.failed";
                ev.message = summary;
                if (!imported.errors.empty()) {
                    ev.message += " (" + imported.errors.front() + ")";
                }
                static_cast<void>(session.emitDiagnostic(ev));
            }
            shell.setStatus(outcome == AssetImportOutcome::Succeeded, summary);
        }
    }
    if (actions.requestSaveScene || actions.requestSaveAndExit) {
        auto selection = shell.selection();
        CommandEnv env{session.sceneEdits(), selection, {}};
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
                return EditorActionOutcome::ExitRequested;
            }
        }
    }
    return EditorActionOutcome::Continue;
}

void applyFocusAction(
    runtime::RuntimeSession& session,
    EditorShell& shell,
    render::FreeCameraController& camera,
    const EditorFrameActions& actions) {
    if (!actions.requestedFocusNode) {
        return;
    }
    const auto focused = focusSceneNode(
        session.sceneEdits(),
        session.activeCamera(),
        camera,
        FocusNodeRequest{.targetNodeId = *actions.requestedFocusNode},
        [&](const render::StaticCamera& nextCam) {
            return session.setCamera(nextCam, /*cameraCut=*/true);
        });
    if (!focused) {
        shell.setStatus(false, focused.error().message);
    } else {
        shell.setStatus(true, "Focused #" + std::to_string(focused->nodeId));
    }
}

void applyViewportAndPresetActions(
    runtime::RuntimeSession& session,
    EditorShell& shell,
    render::FreeCameraController& camera,
    const EditorFrameActions& actions,
    const EditorActionEnvironment& environment) {
    if (actions.requestResetCamera && environment.initialSceneCamera) {
        const auto reset = applyCameraTransaction(
            camera, *environment.initialSceneCamera, [&](const render::StaticCamera& nextCam) {
                return session.setCamera(nextCam, /*cameraCut=*/true);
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
        auto captured = session.captureObservationSettings("interactive", environment.sceneRef);
        if (!captured) {
            shell.setStatus(false, captured.error().message);
        } else if (auto saved =
                       runtime::saveObservationSettings(*actions.requestSavePreset, *captured);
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
            const std::filesystem::path bundled =
                environment.bundledPresets / loadTarget.filename();
            probeErr.clear();
            if (std::filesystem::is_regular_file(bundled, probeErr)) {
                loadTarget = bundled;
            }
        }
        auto loaded = runtime::loadObservationSettings(loadTarget, environment.sceneRef);
        if (!loaded) {
            shell.setStatus(false, loaded.error().message);
        } else {
            if (shell.commands().hasActivePreview()) {
                auto selection = shell.selection();
                CommandEnv env{session.sceneEdits(), selection, {}};
                const auto committed = shell.commands().commitPreviewsOnly(env);
                shell.setSelection(selection);
                if (committed.anyFailed) {
                    shell.setStatus(false, committed.statusMessage);
                    return;
                }
            }
            const std::uint64_t sceneGeneration = session.sceneEdits().activeSceneGeneration();
            const std::optional<render::DirectionalLight> beforeOverride =
                session.sceneDirectionalLightOverride();
            const std::uint64_t revBefore = session.sceneContentRevision();
            if (auto applied = session.applyObservationSettings(*loaded); !applied) {
                shell.setStatus(false, applied.error().message);
            } else {
                if (session.hasActiveStaticScene() && session.sceneContentRevision() != revBefore) {
                    shell.commands().onSceneGenerationChanged(sceneGeneration);
                    shell.commands().recordCommittedCommand(
                        std::make_unique<DirectionalLightEditCmd>(
                            sceneGeneration,
                            beforeOverride,
                            session.sceneDirectionalLightOverride(),
                            "Load Preset: " + pathToUtf8(loadTarget.filename())));
                }
                if (auto camReset = camera.reset(loaded->camera); !camReset) {
                    shell.setStatus(false, camReset.error().message);
                } else {
                    shell.setStatus(true, "Loaded: " + pathToUtf8(loadTarget.filename()));
                }
            }
        }
    }
}

} // namespace

std::expected<EditorActionOutcome, core::Error>
processEditorActions(EditorActionContext context, const EditorFrameActions& actions) {
    if (actions.requestExit) {
        return EditorActionOutcome::ExitRequested;
    }
    if (auto cap =
            context.runtime.setUiCapture(actions.wantCaptureKeyboard, actions.wantCaptureMouse);
        !cap) {
        return std::unexpected(cap.error());
    }

    applyRenderSettingsActions(context.runtime, context.shell, context.settings, actions);
    applyDeveloperActions(context.runtime, context.shell, actions);
    const FrameEditReceipt editReceipt = applySceneActions(context.runtime, context.shell, actions);

    applyFocusAction(context.runtime, context.shell, context.camera, actions);

    const EditorActionOutcome docOutcome = applyDocumentActions(
        context.runtime,
        context.shell,
        context.document,
        editReceipt,
        actions,
        context.environment.assetRoot);
    if (docOutcome == EditorActionOutcome::ExitRequested) {
        return EditorActionOutcome::ExitRequested;
    }

    applyViewportAndPresetActions(
        context.runtime, context.shell, context.camera, actions, context.environment);
    return EditorActionOutcome::Continue;
}

} // namespace ar::app
