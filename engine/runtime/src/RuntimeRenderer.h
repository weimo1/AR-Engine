#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

#include "core/Diagnostics.h"
#include "core/Error.h"
#include "render/frame/FrameTelemetry.h"
#include "render/scene/StaticRenderInput.h"
#include "render/View.h"
#include "render/scene/WorldUploadStats.h"
#include "rhi/Capabilities.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentUpload.h"
#include "render/frame/FrameOutput.h"
#include "render/frame/FrameTimings.h"
#include "render/presentation/OverlayTypes.h"
#include "render/presentation/PresentationSpec.h"
#include "render/scene/StaticSceneDraw.h"
#include "rhi/Query.h"
#include "runtime/FrameTypes.h"
#include "runtime/RuntimeConfig.h"

namespace ar::runtime::detail {

// Immutable per-frame parameter snapshot passed from RuntimeSession to RuntimeRenderer,
// eliminating duplicate business-state setter mirroring.
struct FrameParams {
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint64_t sceneGeneration = 0u;
    bool cameraCut = false;
    std::optional<render::StaticCamera> camera{};
    render::DirectionalLightingState lighting{};
    render::DirectionalShadowSettings shadow{};
    render::HzbSettings hzb{};
    std::optional<render::SceneWorldBounds> sceneBounds{};
    std::optional<render::StaticCamera> frozenShadowCamera{};
    float exposureEV = 0.F;
    render::PostProcessSettings postProcess{};
    render::TransparencyMode transparencyMode = render::TransparencyMode::SortedAlpha;
    render::DebugViewMode debugView = render::DebugViewMode::Final;
    render::SceneOutputMode outputMode = render::SceneOutputMode::Direct;
    render::SkySettings sky{};
    const render::OverlayDrawList* overlay = nullptr;
    render::FrameScreenshot* screenshot = nullptr;
};

// Modern RenderGraph-backed runtime renderer composing rhi::Device, rhi::Swapchain,
// render::Renderer, and peer render components (ViewportTargets, OverlayResources,
// FrameCapture, FrameTelemetry, RenderWorld).
class RuntimeRenderer {
public:
    static std::expected<std::unique_ptr<RuntimeRenderer>, rhi::QueryFailure> open(
        const RuntimeConfig& config,
        const QueryConfig& query,
        core::DiagnosticSession& diagnostics);

    ~RuntimeRenderer();

    RuntimeRenderer(const RuntimeRenderer&) = delete;
    RuntimeRenderer& operator=(const RuntimeRenderer&) = delete;

    [[nodiscard]] const rhi::CapabilityReport& report() const noexcept;

    // Scene history commits on submit, independently of presentation and capture errors.
    [[nodiscard]] std::expected<render::PresentStatus, core::Error>
    presentFrame(const FrameParams& params, bool* sceneSubmitted = nullptr);

    [[nodiscard]] std::expected<void, core::Error>
    replaceStaticScene(const render::StaticRenderInput& input, bool verifyRollback = false);
    [[nodiscard]] std::expected<render::ViewportSnapshot, core::Error>
    configureViewport(render::ViewportRequest request);
    [[nodiscard]] render::ViewportSnapshot viewportSnapshot() const noexcept;
    [[nodiscard]] std::expected<void, core::Error>
    uploadOverlayFont(const render::OverlayFontAtlas& atlas);
    [[nodiscard]] std::expected<render::OverlayTextureId, core::Error>
    registerOverlayTexture(const render::OverlayTextureDesc& desc);
    [[nodiscard]] std::expected<void, core::Error>
    unregisterOverlayTexture(render::OverlayTextureId id);

    [[nodiscard]] std::expected<void, core::Error>
    replaceEnvironment(const render::EnvironmentUpload& upload, bool verifyRollback = false);
    [[nodiscard]] std::expected<ShaderReloadSummary, core::Error> reloadChangedShaders();

    [[nodiscard]] rhi::PresentMode activePresentMode() const noexcept;
    [[nodiscard]] render::CpuFrameTimings lastCpuTimings() const noexcept;
    [[nodiscard]] render::GpuFrameTimings latestGpuTimings() const noexcept;
    [[nodiscard]] render::FrameProfile latestFrameProfile() const;
    [[nodiscard]] std::vector<render::GpuFrameTimings> takeCompletedGpuTimings();
    [[nodiscard]] std::expected<std::vector<render::GpuFrameTimings>, core::Error>
    drainCompletedGpuTimings();
    [[nodiscard]] bool shadowMappingEnabled() const noexcept;
    [[nodiscard]] render::OitSupport oitSupport() const noexcept;
    [[nodiscard]] render::GtaoDepthComputeSupport gtaoDepthComputeSupport() const noexcept;
    [[nodiscard]] render::GtaoComputeSupport gtaoComputeSupport() const noexcept;
    [[nodiscard]] render::GtaoComputeSupport gtaoTemporalSupport() const noexcept;
    [[nodiscard]] render::MotionVectorSupport motionVectorSupport() const noexcept;
    [[nodiscard]] render::TaaSupport taaSupport() const noexcept;
    [[nodiscard]] render::SharpenSupport sharpenSupport() const noexcept;
    [[nodiscard]] render::HzbSupport hzbSupport() const noexcept;
    [[nodiscard]] std::uint64_t staticSceneUploadCount() const noexcept;

    [[nodiscard]] std::expected<void, core::Error>
    applyStaticSceneDelta(const render::StaticRenderInput&, const render::StaticSceneDelta&);
    [[nodiscard]] render::WorldUploadStats lastWorldUpdateStats() const noexcept;
    [[nodiscard]] render::ViewHistoryStats mainViewHistoryStats() const noexcept;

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

enum class PresentFaultInjection : std::uint8_t {
    None = 0u,
    PostSubmitOutOfDate,
    PostSubmitFatalError,
};

// Overrides the post-submit present outcome on the next RuntimeRenderer::presentFrame() after the
// real vkQueuePresentKHR executes, verifying post-submit retirement and recovery semantics.
void injectNextPresentFaultForTesting(PresentFaultInjection fault) noexcept;
#endif

} // namespace ar::runtime::detail
