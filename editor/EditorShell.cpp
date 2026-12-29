#include "editor/EditorShell.h"

#include "core/Profile.h"
#include "editor/ContentBrowserPanel.h"
#include "editor/EditorPreferences.h"
#include "editor/ui/EditorWorkbench.h"
#include "editor/ui/ImGuiBridge.h"
#include "editor/ui/panels/ConsolePanel.h"
#include "editor/ui/panels/ContentBrowserPanelAdapter.h"
#include "editor/ui/panels/HierarchyPanel.h"
#include "editor/ui/panels/InspectorPanel.h"
#include "editor/ui/panels/RenderSettingsPanel.h"
#include "editor/ui/panels/RendererInfoPanel.h"
#include "editor/ui/panels/SceneViewPanel.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <utility>

namespace ar::app {

struct EditorShell::Impl {
    EditorShellConfig config;
    std::filesystem::path prefsPath;
    std::filesystem::path layoutPath;

    ImGuiBridge imgui;
    EditorWorkbench workbench;
    HierarchyPanel* hierarchyPanel = nullptr;

    EditorPreferences prefs{};
    EditorSelection selection{};
    EditorInputRouter router{};
    ConsoleBuffer console{};
    ContentBrowserPanel contentBrowser{};
    ThumbnailManager thumbnails{};
    std::filesystem::path lastAssetRoot;
    bool pendingThumbnailInvalidate = false;
    std::array<char, 128> presetFilenameBuf{};
    CommandService commands{};
    GizmoMode gizmoMode = GizmoMode::Translate;
    std::optional<GizmoDragState> activeGizmoDrag;
    RenderSettingsNavigation renderNav{};

    bool layoutInitialized = false;
    bool loadedIniFromDisk = false;
    bool resetLayoutRequested = false;
    bool unsavedExitPopupRequested = false;
    bool pendingExit = false;
    bool exitRestoredWorkbench = false;
    std::string savedWorkbenchIni;

    bool prevWantTextInput = false;
    bool prevMenuOpen = false;
    bool saveErrorReported = false;

    bool statusOk = true;
    std::string statusMessage;

    std::array<float, kEditorTimingHistoryLength> cpuHistory{};
    std::array<float, kEditorTimingHistoryLength> gpuHistory{};
    std::size_t cpuHistoryOffset = 0u;
    std::size_t gpuHistoryOffset = 0u;
    std::uint64_t lastGpuSampleFrame = 0u;
    double smoothedFrameSeconds = 0.0;

    explicit Impl(EditorShellConfig cfg)
        : config(std::move(cfg)), router(config.initialPureViewport) {
        if (!config.storageDirectory.empty()) {
            prefsPath = config.storageDirectory / "editor_prefs.json";
            layoutPath = config.storageDirectory / "editor_layout.ini";
            const auto loadedPrefs = loadEditorPreferences(prefsPath);
            prefs = loadedPrefs.preferences;
            if (!loadedPrefs.warning.empty()) {
                statusOk = false;
                statusMessage = loadedPrefs.warning;
            }
            const bool layoutSchemaOutdated =
                loadedPrefs.loadedFromFile && prefs.layoutVersion < kCurrentEditorLayoutVersion;
            if (layoutSchemaOutdated) {
                prefs.layoutVersion = kCurrentEditorLayoutVersion;
            } else {
                const auto loadedLayout = loadLayoutIni(layoutPath);
                if (loadedLayout.iniText) {
                    savedWorkbenchIni = *loadedLayout.iniText;
                    loadedIniFromDisk = true;
                } else if (!loadedLayout.warning.empty() && statusMessage.empty()) {
                    statusOk = false;
                    statusMessage = loadedLayout.warning;
                }
            }
        }
        prefs.pureViewport = config.initialPureViewport;
        renderNav.activePage = effectPageFromKey(prefs.activeRenderSettingsPage);
        std::snprintf(
            presetFilenameBuf.data(), presetFilenameBuf.size(), "%s", prefs.presetFilename.c_str());

        if (loadedIniFromDisk && !savedWorkbenchIni.empty()) {
            imgui.loadIniSettings(savedWorkbenchIni);
        }

        // Register workbench panels in deterministic draw order.
        workbench.registerPanel(std::make_unique<SceneViewPanel>());
        hierarchyPanel = &workbench.registerPanel(std::make_unique<HierarchyPanel>());
        workbench.registerPanel(std::make_unique<InspectorPanel>());
        workbench.registerPanel(std::make_unique<RenderSettingsPanel>());
        workbench.registerPanel(std::make_unique<RendererInfoPanel>());
        workbench.registerPanel(std::make_unique<ContentBrowserPanelAdapter>());
        workbench.registerPanel(std::make_unique<ConsolePanel>());
    }

    void cancelActiveGizmoDrag() noexcept {
        if (activeGizmoDrag) {
            commands.requestCancelPreview();
            activeGizmoDrag.reset();
        }
    }

    void captureWorkbenchLayout() {
        std::string ini = imgui.saveIniSettings();
        if (!ini.empty()) {
            savedWorkbenchIni = std::move(ini);
        }
    }

    void persistLayoutIfConfigured() {
        if (layoutPath.empty() || savedWorkbenchIni.empty()) {
            return;
        }
        if (auto saved = saveLayoutIni(layoutPath, savedWorkbenchIni); !saved) {
            if (!saveErrorReported) {
                statusOk = false;
                statusMessage = saved.error();
                saveErrorReported = true;
            }
        }
    }

    void persistPreferencesIfConfigured() {
        if (prefsPath.empty()) {
            return;
        }
        prefs.pureViewport = router.pureViewportMode();
        prefs.presetFilename = sanitizeDisplayUtf8(presetFilenameBuf.data(), 120u);
        prefs.activeRenderSettingsPage = effectPageKey(renderNav.activePage);
        if (auto saved = saveEditorPreferences(prefsPath, prefs); !saved) {
            if (!saveErrorReported) {
                statusOk = false;
                statusMessage = saved.error();
                saveErrorReported = true;
            }
        }
    }
};

EditorShell::EditorShell(EditorShellConfig config)
    : m_impl(std::make_unique<Impl>(std::move(config))) {}

EditorShell::~EditorShell() = default;

EditorFontBuildResult EditorShell::buildFontAtlas() {
    return m_impl->imgui.buildFontAtlas(
        m_impl->config.fontCandidates, m_impl->config.maxAtlasExtent);
}

EditorFrameActions EditorShell::tick(const EditorFrameInput& input) {
    AR_PROFILE_SCOPE_N("Editor.BuildUi");
    m_impl->imgui.makeCurrent();

    if (input.outline != nullptr) {
        if (m_impl->activeGizmoDrag &&
            m_impl->activeGizmoDrag->sceneGeneration != input.outline->sceneGeneration) {
            m_impl->cancelActiveGizmoDrag();
        }
        m_impl->commands.onSceneGenerationChanged(input.outline->sceneGeneration);
        static_cast<void>(reconcileSelection(m_impl->selection, *input.outline));
    } else {
        m_impl->cancelActiveGizmoDrag();
        m_impl->commands.onSceneGenerationChanged(0u);
        m_impl->selection = EditorSelection{};
    }

    if (input.diagnosticsSnapshot) {
        AR_PROFILE_SCOPE_N("Console.Snapshot");
        m_impl->console.merge(*input.diagnosticsSnapshot);
    }

    if (std::isfinite(input.deltaSeconds) && input.deltaSeconds > 1e-5F &&
        input.deltaSeconds < 2.0F) {
        const double dt = static_cast<double>(input.deltaSeconds);
        m_impl->smoothedFrameSeconds = (m_impl->smoothedFrameSeconds <= 0.0)
                                           ? dt
                                           : (m_impl->smoothedFrameSeconds * 0.90 + dt * 0.10);
    }
    if (std::isfinite(input.appFrameMs) && input.appFrameMs >= 0.0) {
        m_impl->cpuHistory[m_impl->cpuHistoryOffset] = static_cast<float>(input.appFrameMs);
        m_impl->cpuHistoryOffset = (m_impl->cpuHistoryOffset + 1u) % kEditorTimingHistoryLength;
    }
    if (input.gpuTimings.available && input.gpuTimings.totalGpuMs &&
        input.gpuTimings.frameNumber != m_impl->lastGpuSampleFrame) {
        m_impl->lastGpuSampleFrame = input.gpuTimings.frameNumber;
        m_impl->gpuHistory[m_impl->gpuHistoryOffset] =
            static_cast<float>(*input.gpuTimings.totalGpuMs);
        m_impl->gpuHistoryOffset = (m_impl->gpuHistoryOffset + 1u) % kEditorTimingHistoryLength;
    }

    const bool currentlyRoaming = m_impl->router.cameraRoamActive();
    const ImGuiInputSummary inputSummary =
        m_impl->imgui.feedWindowEvents(input.windowInput, currentlyRoaming);

    const bool windowActive =
        input.windowInput.focused && input.windowInput.visible && !input.windowInput.minimized;
    if (!input.windowInput.focused || !m_impl->prefs.panels.sceneView) {
        m_impl->cancelActiveGizmoDrag();
    }
    const bool allowF11Now = inputSummary.f11Pressed && windowActive &&
                             !m_impl->prevWantTextInput && !m_impl->prevMenuOpen;
    if (allowF11Now) {
        m_impl->cancelActiveGizmoDrag();
        if (!m_impl->router.pureViewportMode()) {
            m_impl->captureWorkbenchLayout();
            m_impl->persistLayoutIfConfigured();
        } else if (!m_impl->savedWorkbenchIni.empty()) {
            m_impl->imgui.loadIniSettings(m_impl->savedWorkbenchIni);
        }
    }

    const bool targetPureViewport =
        allowF11Now ? !m_impl->router.pureViewportMode() : m_impl->router.pureViewportMode();
    if (targetPureViewport) {
        m_impl->cancelActiveGizmoDrag();
    }

    EditorFrameActions actions{};
    bool menuOpen = false;
    bool menuRequestedPureToggle = false;
    bool sceneViewHovered = false;
    bool uiWantCaptureMouse = false;
    bool uiWantCaptureKeyboard = false;
    bool uiWantTextInput = false;

    const bool canDrawImGui = !targetPureViewport && input.windowInput.windowSize.width > 0 &&
                              input.windowInput.windowSize.height > 0 &&
                              input.windowInput.framebufferSize.width > 0 &&
                              input.windowInput.framebufferSize.height > 0;
    if (canDrawImGui) {
        const auto winW = static_cast<std::uint32_t>(input.windowInput.windowSize.width);
        const auto winH = static_cast<std::uint32_t>(input.windowInput.windowSize.height);
        const auto fbW = static_cast<std::uint32_t>(input.windowInput.framebufferSize.width);
        const auto fbH = static_cast<std::uint32_t>(input.windowInput.framebufferSize.height);
        m_impl->imgui.beginFrame(winW, winH, fbW, fbH, input.deltaSeconds);

        EditorPanelContext panelCtx{
            m_impl->prefs,
            m_impl->selection,
            m_impl->commands,
            m_impl->console,
            m_impl->contentBrowser,
            m_impl->thumbnails,
            m_impl->lastAssetRoot,
            m_impl->pendingThumbnailInvalidate,
            m_impl->presetFilenameBuf,
            m_impl->gizmoMode,
            m_impl->activeGizmoDrag,
            m_impl->renderNav,
            m_impl->statusOk,
            m_impl->statusMessage,
            m_impl->cpuHistory,
            m_impl->cpuHistoryOffset,
            m_impl->gpuHistory,
            m_impl->gpuHistoryOffset,
            m_impl->smoothedFrameSeconds,
            static_cast<float>(fbW) / static_cast<float>(winW),
            static_cast<float>(fbH) / static_cast<float>(winH),
            currentlyRoaming,
            sceneViewHovered,
        };

        m_impl->workbench.drawDockHostAndMenuBar(
            panelCtx,
            input,
            actions,
            m_impl->loadedIniFromDisk,
            m_impl->layoutInitialized,
            m_impl->resetLayoutRequested,
            m_impl->unsavedExitPopupRequested,
            menuRequestedPureToggle);
        m_impl->workbench.drawPanels(panelCtx, input, actions);
        if (m_impl->pendingExit) {
            m_impl->pendingExit = false;
            if (m_impl->commands.isDirty() || m_impl->commands.hasActivePreview()) {
                m_impl->unsavedExitPopupRequested = true;
            } else {
                actions.requestExit = true;
            }
        }
        m_impl->workbench.drawUnsavedExitModal(m_impl->unsavedExitPopupRequested, actions);

        menuOpen = m_impl->imgui.isAnyPopupOpen();
        uiWantCaptureMouse = m_impl->imgui.wantCaptureMouse();
        uiWantCaptureKeyboard = m_impl->imgui.wantCaptureKeyboard();
        uiWantTextInput = m_impl->imgui.wantTextInput();

        actions.drawList = m_impl->imgui.endFrame();
        if (m_impl->imgui.consumeWantSaveIni()) {
            m_impl->captureWorkbenchLayout();
            m_impl->persistLayoutIfConfigured();
        }
    }

    EditorInputFrame routerFrame{};
    routerFrame.windowFocused = input.windowInput.focused;
    routerFrame.windowVisible = input.windowInput.visible;
    routerFrame.windowMinimized = input.windowInput.minimized;
    routerFrame.rmbDown = m_impl->imgui.rmbDown();
    routerFrame.f11Pressed = allowF11Now;
    routerFrame.sceneViewHovered = sceneViewHovered;
    routerFrame.sceneViewAvailable = input.viewport.available &&
                                     actions.requestedViewport.width > 0u &&
                                     actions.requestedViewport.height > 0u;
    routerFrame.uiWantCaptureMouse = uiWantCaptureMouse;
    routerFrame.uiWantCaptureKeyboard = uiWantCaptureKeyboard;
    routerFrame.uiWantTextInput = uiWantTextInput;
    routerFrame.menuOpen = menuOpen;
    routerFrame.gizmoActive = m_impl->activeGizmoDrag.has_value();

    EditorInputDecision decision = m_impl->router.step(routerFrame);
    if (menuRequestedPureToggle && !decision.pureViewportMode) {
        m_impl->cancelActiveGizmoDrag();
        m_impl->captureWorkbenchLayout();
        m_impl->persistLayoutIfConfigured();
        m_impl->router.setPureViewportMode(true);
        decision.pureViewportMode = true;
        decision.modeToggledThisFrame = true;
        decision.cameraRoamActive = false;
        decision.desiredCursorMode = platform::CursorMode::Normal;
        actions.drawList = {};
    }

    m_impl->prevWantTextInput = !decision.pureViewportMode && uiWantTextInput;
    m_impl->prevMenuOpen = !decision.pureViewportMode && menuOpen;

    if (inputSummary.escapePressed) {
        if (m_impl->activeGizmoDrag || m_impl->commands.hasActivePreview()) {
            m_impl->activeGizmoDrag.reset();
            m_impl->commands.requestCancelPreview();
            actions.escapeConsumed = true;
        } else if (menuOpen || uiWantTextInput) {
            actions.escapeConsumed = true;
        }
    }

    if (decision.allowShortcuts && !decision.pureViewportMode && !actions.escapeConsumed) {
        if (inputSummary.reloadShadersShortcutPressed) {
            actions.requestReloadShaders = true;
        } else if (inputSummary.saveShortcutPressed) {
            actions.requestSaveScene = true;
        } else if (inputSummary.undoShortcutPressed) {
            if (!m_impl->activeGizmoDrag && (!canDrawImGui || !m_impl->imgui.isLeftMouseDown())) {
                m_impl->commands.requestCommitPreview();
            }
            if (m_impl->commands.canUndo()) {
                m_impl->commands.requestUndo();
            }
        } else if (inputSummary.redoShortcutPressed) {
            if (!m_impl->activeGizmoDrag && (!canDrawImGui || !m_impl->imgui.isLeftMouseDown())) {
                m_impl->commands.requestCommitPreview();
            }
            if (m_impl->commands.canRedo()) {
                m_impl->commands.requestRedo();
            }
        } else if (inputSummary.duplicateShortcutPressed && m_impl->selection.valid()) {
            actions.requestedDuplicateNode = m_impl->selection.objectId;
        } else if (inputSummary.deleteShortcutPressed && m_impl->selection.valid()) {
            actions.requestedDeleteNode = m_impl->selection.objectId;
        } else if (inputSummary.focusShortcutPressed && m_impl->selection.valid()) {
            actions.requestedFocusNode = m_impl->selection.objectId;
        } else if (inputSummary.gizmoShortcutMode && !m_impl->activeGizmoDrag) {
            m_impl->gizmoMode = *inputSummary.gizmoShortcutMode;
        }
    }

    actions.pureViewportMode = decision.pureViewportMode;
    actions.modeChanged = decision.modeToggledThisFrame || m_impl->exitRestoredWorkbench;
    m_impl->exitRestoredWorkbench = false;
    actions.wantCaptureKeyboard = decision.captureKeyboardForUi;
    actions.wantCaptureMouse = decision.captureMouseForUi;
    actions.cameraRoamActive = decision.cameraRoamActive;
    actions.discardFirstCursorDelta = decision.discardFirstCursorDelta;
    actions.desiredCursorMode = decision.desiredCursorMode;
    actions.sceneViewHovered = sceneViewHovered;
    actions.selection = m_impl->selection;
    return actions;
}

void EditorShell::setPureViewportMode(bool pure) {
    if (m_impl->router.pureViewportMode() == pure) {
        return;
    }
    m_impl->cancelActiveGizmoDrag();
    if (pure) {
        m_impl->captureWorkbenchLayout();
        m_impl->persistLayoutIfConfigured();
    } else if (!m_impl->savedWorkbenchIni.empty()) {
        m_impl->imgui.loadIniSettings(m_impl->savedWorkbenchIni);
    }
    m_impl->router.setPureViewportMode(pure);
}

bool EditorShell::pureViewportMode() const noexcept {
    return m_impl->router.pureViewportMode();
}

void EditorShell::setSelection(EditorSelection selection) noexcept {
    m_impl->selection = selection;
}

EditorSelection EditorShell::selection() const noexcept {
    return m_impl->selection;
}

void EditorShell::setPanelVisibility(EditorPanelVisibility visibility) noexcept {
    m_impl->prefs.panels = visibility;
}

EditorPanelVisibility EditorShell::panelVisibility() const noexcept {
    return m_impl->prefs.panels;
}

void EditorShell::requestResetLayout() noexcept {
    m_impl->resetLayoutRequested = true;
    m_impl->prefs.panels = EditorPanelVisibility{};
}

void EditorShell::setStatus(bool ok, std::string message) {
    m_impl->statusOk = ok;
    m_impl->statusMessage = std::move(message);
}

void EditorShell::requestExit() {
    m_impl->imgui.makeCurrent();
    m_impl->exitRestoredWorkbench |= pureViewportMode();
    setPureViewportMode(false);
    m_impl->pendingExit = true;
}

void EditorShell::saveStateNow() {
    if (!m_impl->router.pureViewportMode()) {
        m_impl->captureWorkbenchLayout();
    }
    m_impl->persistLayoutIfConfigured();
    m_impl->persistPreferencesIfConfigured();
}

std::uint64_t EditorShell::hierarchyTreeBuildCount() const noexcept {
    return m_impl->hierarchyPanel ? m_impl->hierarchyPanel->treeBuildCount() : 0u;
}

CommandService& EditorShell::commands() noexcept {
    return m_impl->commands;
}

const CommandService& EditorShell::commands() const noexcept {
    return m_impl->commands;
}

FrameEditReceipt EditorShell::flushCommands(ICommandBackend& backend, CommandFlushOptions options) {
    CommandEnv env{backend, m_impl->selection, {}};
    auto result = m_impl->commands.flush(env, options);
    if (!result.statusMessage.empty()) {
        setStatus(result.statusOk, result.statusMessage);
    }
    return result;
}

void EditorShell::notifySceneSaved(bool succeeded, std::string message) {
    m_impl->commands.onSaveResult(succeeded);
    if (!message.empty()) {
        setStatus(succeeded, std::move(message));
    }
}

void EditorShell::markSceneDirty() noexcept {
    m_impl->commands.markDirty();
}

bool EditorShell::isSceneDirty() const noexcept {
    return m_impl->commands.isDirty();
}

void EditorShell::setGizmoMode(GizmoMode mode) noexcept {
    m_impl->gizmoMode = mode;
}

GizmoMode EditorShell::gizmoMode() const noexcept {
    return m_impl->gizmoMode;
}

void EditorShell::openRenderSettingsPage(std::string_view pageKey) noexcept {
    m_impl->renderNav.openPage(effectPageFromKey(pageKey), m_impl->prefs.panels);
}

std::string_view EditorShell::activeRenderSettingsPageKey() const noexcept {
    return effectPageKey(m_impl->renderNav.activePage);
}

std::size_t EditorShell::pumpThumbnails(
    const ThumbnailManager::RegisterFn& registerFn,
    const ThumbnailManager::UnregisterFn& unregisterFn) {
    if (m_impl->pendingThumbnailInvalidate) {
        m_impl->thumbnails.invalidateAll(unregisterFn);
        m_impl->pendingThumbnailInvalidate = false;
    }
    m_impl->thumbnails.setAssetRoot(m_impl->lastAssetRoot, unregisterFn);
    return m_impl->thumbnails.pump(registerFn, unregisterFn);
}

void EditorShell::shutdownThumbnails(const ThumbnailManager::UnregisterFn& unregisterFn) {
    m_impl->thumbnails.shutdown(unregisterFn);
}

void EditorShell::refreshContentBrowser(const std::filesystem::path& selectRelativePath) {
    m_impl->contentBrowser.refresh();
    if (!selectRelativePath.empty()) {
        m_impl->contentBrowser.selectAsset(selectRelativePath);
    }
}

} // namespace ar::app
