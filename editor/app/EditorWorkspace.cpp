#include "editor/app/EditorWorkspace.h"
std::expected<ar::app::EditorWorkspace, ar::core::Error> ar::app::EditorWorkspace::create(
    runtime::RuntimeSession& session,
    bool interactive,
    const std::filesystem::path& output,
    StartupDisplayMode mode) {
    EditorWorkspace state;
    if (!interactive) {
        return state;
    }

    state.initialCamera = session.activeCamera();
    if (!state.initialCamera) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "free camera requires an active scene camera"});
    }
    ar::render::FreeCameraSettings camSettings{};
    camSettings.moveSpeed = 7.5F;
    camSettings.sprintMultiplier = 2.8F;
    auto controller = ar::render::FreeCameraController::create(*state.initialCamera, camSettings);
    if (!controller) {
        return std::unexpected(controller.error());
    }
    state.camera = std::move(*controller);

    ar::app::EditorShellConfig shellConfig{};
    shellConfig.storageDirectory = output / "editor";
    shellConfig.initialPureViewport = (mode == ar::app::StartupDisplayMode::PureViewport);
    state.shell = std::make_unique<ar::app::EditorShell>(std::move(shellConfig));

    const auto fontBuilt = state.shell->buildFontAtlas();
    if (auto uploaded = session.uploadOverlayFont(fontBuilt.atlas); !uploaded) {
        return std::unexpected(uploaded.error());
    }
    ar::core::Event fontEvent{};
    fontEvent.level =
        fontBuilt.info.fallbackToBuiltin ? ar::core::LogLevel::Warning : ar::core::LogLevel::Info;
    fontEvent.module = "editor";
    fontEvent.eventId = "editor.font.loaded";
    fontEvent.message =
        "font=" + fontBuilt.info.fontName + " atlas=" + std::to_string(fontBuilt.info.atlasWidth) +
        "x" + std::to_string(fontBuilt.info.atlasHeight) +
        (fontBuilt.info.fallbackToBuiltin ? (" fallback=" + fontBuilt.info.reason) : "");
    static_cast<void>(session.emitDiagnostic(fontEvent));

    const auto initialOutputMode = state.shell->pureViewportMode()
                                       ? ar::runtime::SceneOutputMode::Direct
                                       : ar::runtime::SceneOutputMode::EditorViewport;
    if (auto modeSet = session.setSceneOutputMode(initialOutputMode); !modeSet) {
        return std::unexpected(modeSet.error());
    }
    return state;
}

void ar::app::EditorWorkspace::afterPresent(
    runtime::IViewportResources& session,
    const std::optional<runtime::ViewportRequest>& nextViewportRequest) {
    // Apply panel-driven viewport resize AFTER presentFrame so the current frame's Overlay
    // draw commands always reference the viewport generation that was active during tick().
    if (nextViewportRequest) {
        const auto currentVp = session.viewportSnapshot();
        const bool wantActive = nextViewportRequest->width > 0u && nextViewportRequest->height > 0u;
        const bool needsConfigure =
            (wantActive != currentVp.available) ||
            (wantActive && (currentVp.width != nextViewportRequest->width ||
                            currentVp.height != nextViewportRequest->height));
        if (needsConfigure) {
            if (auto configured = session.configureViewport(*nextViewportRequest);
                !configured && shell) {
                shell->setStatus(false, configured.error().message);
            }
        }
    }

    // Pump thumbnail generation, refresh invalidation, and LRU eviction AFTER presentFrame so
    // the frame's OverlayDrawList never references a texture id unregistered mid-frame.
    if (shell) {
        static_cast<void>(shell->pumpThumbnails(
            [&](const ar::runtime::OverlayTextureDesc& desc) {
                return session.registerOverlayTexture(desc);
            },
            [&](ar::runtime::OverlayTextureId id) {
                return session.unregisterOverlayTexture(id);
            }));
    }
}

void ar::app::EditorWorkspace::close(runtime::RuntimeSession& session) {
    if (shell) {
        auto& backend = session.sceneEdits();
        auto selection = shell->selection();
        CommandEnv env{backend, selection, {}};
        if (auto cancelled = shell->commands().cancelPendingEdits(env); !cancelled) {
            core::Event event{};
            event.level = core::LogLevel::Warning;
            event.module = "editor";
            event.eventId = "editor.close.preview-cancel-failed";
            event.message = cancelled.error().message;
            static_cast<void>(session.emitDiagnostic(event));
        }
        // Preferences/layout only; closing after Discard must never save scene edits.
        shell->saveStateNow();
        shell->shutdownThumbnails(
            [&](runtime::OverlayTextureId id) { return session.unregisterOverlayTexture(id); });
        // Destroy Workbench and ImGuiContext while Window, Device and overlays still exist.
        shell.reset();
    }
    camera.reset();
    initialCamera.reset();
    if (cursorMode != platform::CursorMode::Normal) {
        static_cast<void>(session.setCursorMode(platform::CursorMode::Normal));
        cursorMode = platform::CursorMode::Normal;
    }
}
