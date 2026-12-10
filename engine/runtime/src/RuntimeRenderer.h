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
#include "render/View.h"
#include "render/WorldUploadStats.h"
#include "rhi/Capabilities.h"
#include "rhi/EnvironmentUpload.h"
#include "rhi/FrameOutput.h"
#include "rhi/FrameTimings.h"
#include "rhi/Overlay.h"
#include "rhi/PresentationSpec.h"
#include "rhi/Query.h"
#include "rhi/StaticSceneDraw.h"
#include "runtime/FrameTypes.h"
#include "runtime/RuntimeConfig.h"

namespace ar::runtime::detail {

// Immutable per-frame parameter snapshot passed from RuntimeSession to RuntimeRenderer,
// eliminating duplicate business-state setter mirroring.
struct FrameParams {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::optional<render::StaticCamera> camera{};
    rhi::DirectionalLightingState lighting{};
    float exposureEV = 0.F;
    render::PostProcessSettings postProcess{};
    rhi::DebugViewMode debugView = rhi::DebugViewMode::Final;
    rhi::SceneOutputMode outputMode = rhi::SceneOutputMode::Direct;
    rhi::SkySettings sky{};
    const rhi::OverlayDrawList* overlay = nullptr;
    rhi::FrameScreenshot* screenshot = nullptr;
};

// Modern RenderGraph-backed runtime renderer composing rhi::Device, rhi::Swapchain,
// render::Renderer, and peer render components (ViewportTargets, OverlayResources,
// FrameCapture, FrameTelemetry, RenderWorld).
class RuntimeRenderer {
public:
    static std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> open(
        const RuntimeConfig& config,
        const rhi::QueryConfig& query,
        core::DiagnosticSession& diagnostics);

    // Only migrate known legacy shader pairs; custom programs retain their old entry.
    [[nodiscard]] static bool supportsStaticPreview(const RuntimeConfig&, const rhi::QueryConfig&);
    [[nodiscard]] static bool supportsBindingSample(const RuntimeConfig&, const rhi::QueryConfig&);
    [[nodiscard]] static bool supportsGpuDrivenDemo(const RuntimeConfig&, const rhi::QueryConfig&);

    ~RuntimeRenderer();

    RuntimeRenderer(const RuntimeRenderer&) = delete;
    RuntimeRenderer& operator=(const RuntimeRenderer&) = delete;

    [[nodiscard]] const rhi::CapabilityReport& report() const noexcept;

    [[nodiscard]] std::expected<rhi::PresentStatus, core::Error>
    presentFrame(const FrameParams& params);

    [[nodiscard]] std::expected<void, core::Error>
    replaceStaticScene(const render::StaticRenderInput& input, bool verifyRollback = false);
    [[nodiscard]] std::expected<rhi::ViewportSnapshot, core::Error>
    configureViewport(rhi::ViewportRequest request);
    [[nodiscard]] rhi::ViewportSnapshot viewportSnapshot() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    uploadOverlayFont(const rhi::OverlayFontAtlas& atlas);
    [[nodiscard]] std::expected<rhi::OverlayTextureId, core::Error>
    registerOverlayTexture(const rhi::OverlayTextureDesc& desc);
    [[nodiscard]] std::expected<void, core::Error>
    unregisterOverlayTexture(rhi::OverlayTextureId id);

    [[nodiscard]] std::expected<void, core::Error>
    replaceEnvironment(const rhi::EnvironmentUpload& upload, bool verifyRollback = false);
    [[nodiscard]] std::expected<ShaderReloadSummary, core::Error> reloadChangedShaders();

    [[nodiscard]] rhi::PresentMode activePresentMode() const noexcept;
    [[nodiscard]] rhi::CpuFrameTimings lastCpuTimings() const noexcept;
    [[nodiscard]] rhi::GpuFrameTimings latestGpuTimings() const noexcept;
    [[nodiscard]] std::vector<rhi::GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::expected<std::vector<rhi::GpuFrameTimings>, core::Error>
    drainCompletedGpuTimings();
    [[nodiscard]] bool shadowMappingEnabled() const noexcept;
    [[nodiscard]] std::uint64_t staticSceneUploadCount() const noexcept;

    [[nodiscard]] std::expected<void, core::Error>
    applyStaticSceneDelta(const render::StaticRenderInput&, const render::StaticSceneDelta&);
    [[nodiscard]] render::WorldUploadStats lastWorldUpdateStats() const noexcept;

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
