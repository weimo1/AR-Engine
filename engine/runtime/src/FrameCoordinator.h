#pragma once
#include <functional>
#include "runtime/RuntimeSession.h"
namespace ar::platform {
class Window;
}
namespace ar::runtime::detail {
class RuntimeRenderer;
class SceneCoordinator;
class AssetCoordinator;
// Explicit single-Vulkan routing, not a generic backend abstraction. Borrowed for one call.
struct FrameBackend {
    RuntimeRenderer* modern;
};
struct FrameSettings {
    float exposureEV = 0;
    render::PostProcessSettings postProcess{};
    render::TransparencyMode transparencyMode = render::TransparencyMode::SortedAlpha;
    render::DebugViewMode debugView = render::DebugViewMode::Final;
    render::SceneOutputMode outputMode = render::SceneOutputMode::Direct;
};
class FrameCoordinator {
public:
    FrameCoordinator();
    ~FrameCoordinator();
    std::expected<void, core::Error> openWindow(const RuntimeConfig&, QueryConfig&);
    void closeWindow(const std::vector<core::ResidualResource>&) noexcept;
    [[nodiscard]] bool hasWindow() const noexcept {
        return m_window != nullptr;
    }
    std::expected<FrameStatus, core::Error> presentFrame(
        FrameBackend,
        SceneCoordinator&,
        AssetCoordinator&,
        const std::function<void()>& beforeFrame,
        const PresentFrameRequest& request);
    std::expected<FrameInputSnapshot, core::Error> pollFrameInput();
    void finishFrameWithoutPresent() noexcept {
        m_frameInputPolled = false;
    }
    void cancelCloseRequest() noexcept {
        if (m_window) {
            m_window->cancelCloseRequest();
        }
    }
    std::expected<void, core::Error> setUiCapture(bool, bool);
    std::expected<platform::InputState, core::Error> sampleCameraInput();
    std::expected<platform::InputState, core::Error> sampleWindowInput();
    std::expected<void, core::Error> setCursorMode(platform::CursorMode);
    [[nodiscard]] std::optional<platform::CursorMode> cursorMode() const noexcept;
    [[nodiscard]] const FrameSettings& settings() const noexcept {
        return m_settings;
    }
    [[nodiscard]] const std::optional<core::Error>& error() const noexcept {
        return m_error;
    }
    void acceptExposure(float ev) noexcept {
        m_settings.exposureEV = ev;
    }
    void acceptPostProcess(const render::PostProcessSettings& settings) noexcept {
        m_settings.postProcess = settings;
    }
    void acceptTransparencyMode(render::TransparencyMode mode) noexcept {
        m_settings.transparencyMode = mode;
    }
    void acceptDebugView(render::DebugViewMode mode) noexcept {
        m_settings.debugView = mode;
    }
    void acceptOutputMode(render::SceneOutputMode mode) noexcept {
        m_settings.outputMode = mode;
    }

private:
    std::unique_ptr<platform::Window> m_window;
    FrameSettings m_settings;
    std::optional<core::Error> m_error;
    bool m_frameInputPolled = false;
};
} // namespace ar::runtime::detail
