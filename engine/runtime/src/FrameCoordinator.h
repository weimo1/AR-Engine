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
    render::DirectionalShadowSettings shadow{};
    render::HzbSettings hzb{};
    std::optional<render::StaticCamera> frozenShadowCamera{};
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
    [[nodiscard]] std::uint64_t activeInputCycle() const noexcept {
        return m_activeInputCycle;
    }
    [[nodiscard]] bool isInputCycleActive(std::uint64_t cycle) const noexcept {
        return cycle != 0u && m_activeInputCycle == cycle;
    }
    void finishFrameWithoutPresent() noexcept {
        m_activeInputCycle = 0u;
    }
    void finishInputCycle(std::uint64_t cycle) noexcept {
        if (cycle != 0u && m_activeInputCycle == cycle) {
            m_activeInputCycle = 0u;
        }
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
    void acceptShadowSettings(
        const render::DirectionalShadowSettings& settings,
        const std::optional<render::StaticCamera>& activeCamera = std::nullopt) noexcept {
        const bool wasFrozen = m_settings.shadow.freezeFrustum;
        m_settings.shadow = settings;
        if (!settings.freezeFrustum) {
            m_settings.frozenShadowCamera.reset();
        } else if (!wasFrozen || !m_settings.frozenShadowCamera.has_value()) {
            m_settings.frozenShadowCamera = activeCamera;
        }
    }
    void clearFrozenShadowFrustum() noexcept {
        m_settings.shadow.freezeFrustum = false;
        m_settings.shadow.freezeAdaptiveRange = false;
        m_settings.frozenShadowCamera.reset();
    }
    void acceptPostProcess(const render::PostProcessSettings& settings) noexcept {
        m_settings.postProcess = settings;
    }
    void acceptHzbSettings(const render::HzbSettings& settings) noexcept {
        m_settings.hzb = settings;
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
    void requestCameraCut() noexcept {
        m_pendingCameraCut = true;
    }

private:
    std::unique_ptr<platform::Window> m_window;
    FrameSettings m_settings;
    std::optional<core::Error> m_error;
    std::uint64_t m_activeInputCycle = 0u;
    std::uint64_t m_nextInputCycle = 1u;
    bool m_pendingCameraCut = false;
};
} // namespace ar::runtime::detail
