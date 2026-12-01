#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "render/StaticRenderInput.h"
#include "rhi/Capabilities.h"
#include "rhi/EnvironmentUpload.h"
#include "rhi/FrameTimings.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationSpec.h"
#include "rhi/RhiSession.h"
#include "rhi/StaticSceneDraw.h"
#include "runtime/RuntimeConfig.h"

namespace ar::runtime::detail {

// Modern RenderGraph-backed runtime renderer owning rhi::Device, rhi::Swapchain,
// render::Renderer, render::SceneResources, and render::EnvironmentResources.
// Replaces legacy RhiSession presentation passes for all deferred/GBuffer sessions.
class RuntimeRenderer {
public:
    static std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> open(
        const RuntimeConfig& config,
        const rhi::QueryConfig& query,
        core::DiagnosticSession& diagnostics);

    ~RuntimeRenderer();

    RuntimeRenderer(const RuntimeRenderer&) = delete;
    RuntimeRenderer& operator=(const RuntimeRenderer&) = delete;

    [[nodiscard]] const rhi::CapabilityReport& report() const noexcept;

    [[nodiscard]] std::expected<rhi::PresentStatus, core::Error> presentFrame(
        std::uint32_t width,
        std::uint32_t height,
        rhi::FrameScreenshot* screenshot = nullptr,
        const rhi::OverlayDrawList* overlay = nullptr);

    [[nodiscard]] std::expected<void, core::Error>
    replaceStaticScene(const render::StaticRenderInput& input, bool verifyRollback = false);
    [[nodiscard]] std::expected<void, core::Error> setCamera(const render::StaticCamera& camera);
    [[nodiscard]] std::expected<void, core::Error>
    setDirectionalLighting(const rhi::DirectionalLightingState& state);
    [[nodiscard]] std::expected<void, core::Error> setExposureEV(float exposureEV);
    [[nodiscard]] std::expected<void, core::Error> setDebugView(rhi::DebugViewMode mode);
    [[nodiscard]] std::expected<void, core::Error> setSceneOutputMode(rhi::SceneOutputMode mode);
    [[nodiscard]] rhi::SceneOutputMode sceneOutputMode() const noexcept;
    [[nodiscard]] std::expected<rhi::ViewportSnapshot, core::Error>
    configureViewport(rhi::ViewportRequest request);
    [[nodiscard]] rhi::ViewportSnapshot viewportSnapshot() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    uploadOverlayFont(const rhi::OverlayFontAtlas& atlas);
    [[nodiscard]] std::expected<rhi::OverlayTextureId, core::Error>
    registerOverlayTexture(const rhi::OverlayTextureDesc& desc);
    [[nodiscard]] std::expected<void, core::Error>
    unregisterOverlayTexture(rhi::OverlayTextureId id);

    [[nodiscard]] std::expected<void, core::Error> replaceEnvironment(
        const rhi::EnvironmentUpload& upload,
        bool verifyRollback = false,
        std::optional<rhi::SkySettings> atomicSkySettings = std::nullopt);
    [[nodiscard]] std::expected<void, core::Error> setSkySettings(const rhi::SkySettings& settings);
    [[nodiscard]] rhi::SkySettings activeSkySettings() const noexcept;

    [[nodiscard]] rhi::PresentMode activePresentMode() const noexcept;
    [[nodiscard]] rhi::CpuFrameTimings lastCpuTimings() const noexcept;
    [[nodiscard]] rhi::GpuFrameTimings latestGpuTimings() const noexcept;
    [[nodiscard]] std::vector<rhi::GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::expected<std::vector<rhi::GpuFrameTimings>, core::Error>
    drainCompletedGpuTimings();
    [[nodiscard]] bool shadowMappingEnabled() const noexcept;
    [[nodiscard]] std::uint64_t staticSceneUploadCount() const noexcept;

    rhi::CloseResult close();

private:
    struct Impl;
    explicit RuntimeRenderer(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};

#ifdef AR_ENABLE_TEST_HOOKS
// Forces the next RuntimeRenderer::presentFrame() to fail AFTER swapchain->acquireNextImage()
// and BEFORE swapchain->present(), verifying swapchain image & semaphore recovery.
void failNextPresentAfterAcquireForTesting() noexcept;
#endif

} // namespace ar::runtime::detail
