#include "FrameCoordinator.h"
#include <algorithm>
#include <utility>
#include "RuntimeRenderer.h"
#include "SceneCoordinator.h"
#include "AssetCoordinator.h"
#include "platform/Window.h"
#include "render/presentation/PresentationSpec.h"
namespace ar::runtime::detail {
namespace {
constexpr double kWindowEventWaitSeconds = 0.05;
core::Error makeError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return {category, stage, std::move(message), std::nullopt};
}
} // namespace
FrameCoordinator::FrameCoordinator() = default;
FrameCoordinator::~FrameCoordinator() = default;
std::expected<void, core::Error>
FrameCoordinator::openWindow(const RuntimeConfig& config, QueryConfig& query) {
    if (!config.window) {
        return {};
    }
    auto opened = platform::Window::open(*config.window);
    if (!opened) {
        return std::unexpected(std::move(opened.error()));
    }
    m_window = std::move(*opened);
    std::vector<std::string> extensions;
    if (std::holds_alternative<rhi::ExplicitLoaderPath>(query.loader)) {
        extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
    } else {
        auto required = m_window->requiredInstanceExtensions();
        if (!required) {
            return std::unexpected(std::move(required.error()));
        }
        extensions = std::move(*required);
    }
    const auto size = m_window->framebufferSize();
    if (size.width <= 0 || size.height <= 0) {
        return std::unexpected(makeError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "window has no drawable framebuffer"));
    }
    query.presentation = Win32Presentation{
        m_window->nativeWin32Handle(),
        std::move(extensions),
        static_cast<std::uint32_t>(size.width),
        static_cast<std::uint32_t>(size.height),
        config.presentMode};
    return {};
}

void FrameCoordinator::closeWindow(const std::vector<core::ResidualResource>& retained) noexcept {
    m_activeInputCycle = 0u;
    if (std::ranges::any_of(retained, [](const auto& resource) {
            return resource.kind == core::ResourceKind::Presentation;
        })) {
        // The surface still uses the HWND. The quarantined process keeps it until exit.
        (void)m_window.release();
    } else {
        m_window.reset();
    }
}
std::expected<FrameStatus, core::Error> FrameCoordinator::presentFrame(
    FrameBackend backend,
    SceneCoordinator& scenes,
    AssetCoordinator& assets,
    const std::function<void()>& beforeFrame,
    const PresentFrameRequest& request) {
    render::FrameScreenshot* screenshot = request.screenshot;
    const render::OverlayDrawList* overlay = request.overlay;
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (!backend.modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active frame backend"));
    }
    if (m_error) {
        return std::unexpected(*m_error);
    }
    if (request.pollPolicy == EventPollPolicy::PollAtEntry && m_activeInputCycle != 0u) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "frame input was already polled this frame; use EventPollPolicy::AlreadyPolled"));
    }
    auto& window = *m_window;
    if (request.pollPolicy == EventPollPolicy::PollAtEntry) {
        window.pollEvents();
    }
    m_activeInputCycle = 0u;
    if (window.shouldClose()) {
        return FrameStatus::Closed;
    }
    const auto size = window.framebufferSize();
    if (window.isMinimized() || size.width <= 0 || size.height <= 0) {
        window.waitEvents(kWindowEventWaitSeconds);
        return window.shouldClose() ? FrameStatus::Closed : FrameStatus::Paused;
    }
    // Publish any completed async environment bake at frame boundary before rendering.
    beforeFrame();
    if (scenes.hasSession() && !scenes.input()) {
        if (scenes.hasPendingOpen()) {
            window.waitEvents(kWindowEventWaitSeconds);
            return FrameStatus::Paused;
        }
        if (scenes.lastError()) {
            return std::unexpected(*scenes.lastError());
        }
    }
    const auto presented = [&]() {
        detail::FrameParams params{};
        params.width = static_cast<std::uint32_t>(size.width);
        params.height = static_cast<std::uint32_t>(size.height);
        params.sceneGeneration = scenes.generation();
        params.cameraCut = m_pendingCameraCut;
        params.camera = scenes.published().camera;
        params.lighting = scenes.published().lighting;
        params.shadow = m_settings.shadow;
        params.hzb = m_settings.hzb;
        params.sceneBounds = scenes.published().bounds;
        if (m_settings.shadow.freezeFrustum) {
            if (!m_settings.frozenShadowCamera.has_value() &&
                scenes.published().camera.has_value()) {
                m_settings.frozenShadowCamera = scenes.published().camera;
            }
            params.frozenShadowCamera = m_settings.frozenShadowCamera;
        }
        params.exposureEV = m_settings.exposureEV;
        params.postProcess = m_settings.postProcess;
        params.transparencyMode = m_settings.transparencyMode;
        params.debugView = m_settings.debugView;
        params.outputMode = m_settings.outputMode;
        params.sky = assets.sky();
        params.overlay = overlay;
        params.screenshot = screenshot;
        bool sceneSubmitted = false;
        auto result = backend.modern->presentFrame(params, &sceneSubmitted);
        // Preserve the cut across pre-submit retries and overlay-only frames.
        if (sceneSubmitted) {
            m_pendingCameraCut = false;
        }
        return result;
    }();
    if (!presented) {
        if (presented.error().stage != core::ErrorStage::Validation) {
            m_error = presented.error();
        }
        return std::unexpected(presented.error());
    }
    if (*presented == render::PresentStatus::Retry) {
        window.waitEvents(kWindowEventWaitSeconds);
        return window.shouldClose() ? FrameStatus::Closed : FrameStatus::Paused;
    }
    if (screenshot && screenshot->rawProbes) {
        std::optional<render::StaticCamera> camera = scenes.published().camera;
        if (!camera && scenes.hasSession()) {
            if (const auto input = scenes.input()) {
                camera = input->camera;
            }
        }
        const std::uint32_t probeWidth = screenshot->rawProbes->extentWidth > 0u
                                             ? screenshot->rawProbes->extentWidth
                                             : screenshot->width;
        const std::uint32_t probeHeight = screenshot->rawProbes->extentHeight > 0u
                                              ? screenshot->rawProbes->extentHeight
                                              : screenshot->height;
        screenshot->gbuffer = render::decodeGBufferProbes(
            *screenshot->rawProbes, probeWidth, probeHeight, camera ? &*camera : nullptr);
    }
    return FrameStatus::Presented;
}

std::expected<FrameInputSnapshot, core::Error> FrameCoordinator::pollFrameInput() {
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (m_activeInputCycle != 0u) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "frame input was already polled this frame; present with AlreadyPolled or call "
            "finishFrameWithoutPresent()"));
    }
    auto& window = *m_window;
    window.pollEvents();
    const std::uint64_t cycle = (m_nextInputCycle == 0u) ? 1u : m_nextInputCycle;
    m_nextInputCycle = cycle + 1u;
    m_activeInputCycle = cycle;
    FrameInputSnapshot snapshot{};
    snapshot.windowSize = window.windowSize();
    snapshot.framebufferSize = window.framebufferSize();
    snapshot.uiEvents = window.takeUiEvents();
    snapshot.minimized = window.isMinimized();
    snapshot.closeRequested = window.shouldClose();
    snapshot.visible = window.isVisible();
    snapshot.focused = window.isFocused();
    for (const auto& event : snapshot.uiEvents) {
        if (event.kind == platform::UiInputEvent::Kind::Focus) {
            snapshot.focused = event.pressed;
        }
    }
    return snapshot;
}

std::expected<void, core::Error>
FrameCoordinator::setUiCapture(bool captureKeyboard, bool captureMouse) {
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    m_window->setUiCapture(captureKeyboard, captureMouse);
    return {};
}

std::expected<platform::InputState, core::Error> FrameCoordinator::sampleCameraInput() {
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_window->sampleInput(platform::EventPollPolicy::AlreadyPolled);
}

std::expected<platform::InputState, core::Error> FrameCoordinator::sampleWindowInput() {
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (m_activeInputCycle != 0u) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "window input was already polled this frame; use sampleCameraInput() or call "
            "finishFrameWithoutPresent()"));
    }
    const std::uint64_t cycle = (m_nextInputCycle == 0u) ? 1u : m_nextInputCycle;
    m_nextInputCycle = cycle + 1u;
    m_activeInputCycle = cycle;
    return m_window->sampleInput(platform::EventPollPolicy::PollAtEntry);
}

std::expected<void, core::Error> FrameCoordinator::setCursorMode(platform::CursorMode mode) {
    if (!m_window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (mode == platform::CursorMode::Disabled && !m_window->isVisible()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "disabled cursor mode requires a visible window"));
    }
    m_window->setCursorMode(mode);
    return {};
}

std::optional<platform::CursorMode> FrameCoordinator::cursorMode() const noexcept {
    if (!m_window) {
        return std::nullopt;
    }
    return m_window->cursorMode();
}

} // namespace ar::runtime::detail
