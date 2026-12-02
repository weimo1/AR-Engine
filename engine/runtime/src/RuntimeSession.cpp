#include "runtime/RuntimeSession.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <thread>

#include "CapabilityJson.h"
#include "RuntimeRenderer.h"
#include "assets/EnvironmentAsset.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Error.h"
#include "core/JobSystem.h"
#include "core/Profile.h"
#include "render/DirectionalShadow.h"
#include "render/EnvironmentLighting.h"
#include "render/PresentationSpec.h"
#include "render/StaticSceneRenderer.h"
#include "render/ViewPreparation.h"
#include "render/StaticSceneVisibility.h"
#include "rhi/Capabilities.h"
#include "rhi/RhiSession.h"
#include "runtime/RuntimeConfig.h"
#include "runtime/StaticSceneSession.h"

namespace ar::runtime {
namespace {

constexpr std::uint32_t kApiVersion1_3 = rhi::makeApiVersion(1, 3);
constexpr double kWindowEventWaitSeconds = 0.05;

core::ResultKind resultKindFor(core::ErrorCategory category) noexcept {
    switch (category) {
    case core::ErrorCategory::InvalidArguments:
    case core::ErrorCategory::InvalidState:
        return core::ResultKind::InvalidArguments;
    case core::ErrorCategory::ApiVersionUnsupported:
    case core::ErrorCategory::ApiVariantUnsupported:
    case core::ErrorCategory::RequestedApiUnsupported:
        return core::ResultKind::Unsupported;
    case core::ErrorCategory::OutputFailed:
        return core::ResultKind::OutputFailed;
    default:
        return core::ResultKind::InitializationFailed;
    }
}

core::Error makeError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

// Requested API and mode must agree before any OS load happens, so a mismatch never touches the
// loader or writes a diagnostic run.
std::optional<core::Error> validateModeRequest(const RuntimeConfig& config) {
    const std::uint32_t requested = config.query.requestedApi;
    const bool presentationModeAllowed =
        config.mode == QueryMode::Development || config.mode == QueryMode::RequireProduct;
    if (config.query.presentation ||
        (config.window && (!config.query.createGraphicsDevice || !presentationModeAllowed))) {
        return makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "runtime presentation requires a runtime window and a development or require_product "
            "graphics device");
    }
    switch (config.mode) {
    case QueryMode::Inspect:
        if (requested != kApiVersion1_3 && requested != rhi::kApiVersion1_4) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "inspect mode accepts a requested API of 1.3 or 1.4");
        }
        return std::nullopt;
    case QueryMode::RequireProduct:
        if (requested != rhi::kApiVersion1_4) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "require_product mode requires a requested API of 1.4");
        }
        return std::nullopt;
    case QueryMode::Development:
        if (requested != kApiVersion1_3) {
            return makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "development mode requires an explicit requested API of 1.3");
        }
        return std::nullopt;
    }
    return makeError(
        core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, "unknown query mode");
}

core::EndResult rejectedStart(const core::Error& error) {
    core::EndResult result;
    const core::ResultKind kind = resultKindFor(error.category);
    result.result = kind;
    result.primaryResult = kind;
    result.primaryError = error;
    result.diagnosticsComplete = false;
    result.resourcesReleased = true;
    return result;
}

core::RunSummaryIdentity identityFor(const core::BuildInfo& build) {
    return core::RunSummaryIdentity{
        build.buildId, build.inputHash, build.configuration, build.source};
}

std::string pathToUtf8(const std::filesystem::path& path) {
    const auto u8 = path.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

bool hasHdrExtension(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    for (char& ch : ext) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return ext == ".hdr";
}

bool hasParentTraversal(const std::filesystem::path& path) {
    for (const auto& part : path) {
        if (part == "..") {
            return true;
        }
    }
    return false;
}

bool pathWithinRoot(const std::filesystem::path& candidate, const std::filesystem::path& root) {
    auto rootIt = root.begin();
    auto candIt = candidate.begin();
    for (; rootIt != root.end(); ++rootIt, ++candIt) {
        if (candIt == candidate.end() || *candIt != *rootIt) {
            return false;
        }
    }
    return true;
}

const char* presetLabel(render::EnvironmentPreset preset) noexcept {
    switch (preset) {
    case render::EnvironmentPreset::Constant:
        return "preset:constant";
    case render::EnvironmentPreset::Directional:
        return "preset:directional";
    }
    return "preset:unknown";
}

} // namespace

struct RuntimeSession::Impl {
    struct CompletedEnvironment {
        EnvironmentRequestId requestId = 0u;
        std::uint64_t sceneGeneration = 0u;
        std::string sourceLabel;
        std::uint32_t sourceWidth = 0u;
        std::uint32_t sourceHeight = 0u;
        bool downscaled = false;
        double decodeMs = 0.0;
        double bakeMs = 0.0;
        std::optional<rhi::SkySettings> applySkySettings;
        bool verifyUploadRollback = false;
        std::optional<render::PackedBakedEnvironment> packed;
        std::string errorStage;
        std::string errorMessage;
        bool cancelled = false;
    };

    RuntimeConfig config;
    std::unique_ptr<core::DiagnosticSession> diagnostics;
    std::unique_ptr<platform::Window> window;
    std::unique_ptr<rhi::RhiSession> rhi;
    std::unique_ptr<detail::RuntimeRenderer> modern;
    std::unique_ptr<core::JobSystem> envJobs; // Shared by scene imports and environment work.
    std::unique_ptr<StaticSceneSession> staticScene;
    std::filesystem::path pendingSceneSource;
    bool pendingSceneVerifyRollback = false;
    std::optional<core::Error> sceneLoadError;

    [[nodiscard]] bool hasBackend() const noexcept {
        return modern != nullptr || rhi != nullptr;
    }
    [[nodiscard]] bool backendShadowsEnabled() const noexcept {
        return modern ? modern->shadowMappingEnabled() : (rhi && rhi->shadowMappingEnabled());
    }
    [[nodiscard]] rhi::CloseResult closeBackend() {
        if (modern) {
            staticSceneUploadCount = modern->staticSceneUploadCount();
            auto res = modern->close();
            modern.reset();
            return res;
        }
        if (rhi) {
            staticSceneUploadCount = rhi->staticSceneUploadCount();
            auto res = rhi->close();
            rhi.reset();
            return res;
        }
        return {};
    }
    std::mutex envMutex;
    std::optional<CompletedEnvironment> envMailbox;
    std::atomic<EnvironmentRequestId> latestEnvRequestId{0u};
    std::atomic<std::uint64_t> activeEnvSceneGeneration{0u};
    std::atomic<bool> envShuttingDown{false};
    std::optional<core::CancelSource> currentEnvCancel;
    EnvironmentStatus envStatus{};
    std::optional<render::StaticCamera> activeCamera;
    std::optional<render::SceneWorldBounds> activeSceneBounds;
    std::optional<render::EffectiveDirectionalLight> activeDirectionalLight;
    rhi::DirectionalLightingState activeLightingState{};
    float activeExposureEV = 0.F;
    rhi::DebugViewMode activeDebugView = rhi::DebugViewMode::Final;
    rhi::SceneOutputMode activeOutputMode = rhi::SceneOutputMode::Direct;
    rhi::SkySettings activeSkySettings{};
    std::uint32_t activeInstanceCount = 0u;
    std::uint64_t staticSceneUploadCount = 0;

    void shutdownEnvironmentWorkers() noexcept {
        envShuttingDown.store(true, std::memory_order_release);
        if (currentEnvCancel) {
            currentEnvCancel->cancel();
        }
        if (staticScene) {
            staticScene->closeAssetRequests();
        }
        if (envJobs) {
            envJobs->stopAccepting();
            envJobs->shutdown();
            envJobs.reset();
        }
        std::lock_guard<std::mutex> lock(envMutex);
        envMailbox.reset();
    }

    std::expected<rhi::DirectionalLightingState, core::Error> buildLightingState(
        const render::EffectiveDirectionalLight& effective,
        const render::SceneWorldBounds& bounds) const {
        rhi::DirectionalLightingState state{};
        if (effective.legacyViewSpace) {
            return state;
        }
        state.legacyViewSpace = false;
        state.directionWorld = effective.directionWorld;
        state.color = effective.color;
        state.intensity = effective.intensity;
        state.shadowEnabled = effective.castShadows;
        if (config.query.deferredLighting && config.query.deferredLighting->shadow) {
            const auto& shadowCfg = *config.query.deferredLighting->shadow;
            state.normalBias = shadowCfg.normalBias;
            state.depthBias = shadowCfg.depthBias;
            state.pcfRadiusTexels = shadowCfg.pcfRadiusTexels;
            if (effective.castShadows) {
                const render::DirectionalLight light{
                    effective.directionWorld, effective.color, effective.intensity, true};
                const render::DirectionalShadowConfig shadowConfig{
                    shadowCfg.resolution,
                    shadowCfg.normalBias,
                    shadowCfg.depthBias,
                    shadowCfg.pcfRadiusTexels};
                auto shadowView = render::buildDirectionalShadowView(bounds, light, shadowConfig);
                if (!shadowView) {
                    return std::unexpected(std::move(shadowView.error()));
                }
                state.lightViewProj = shadowView->lightViewProj;
            }
        }
        return state;
    }
    std::expected<void, core::Error> prepareSceneInput(const render::StaticRenderInput& input) {
        if (modern) {
            if (const auto* delta = staticScene->pendingRenderDelta()) {
                return modern->applyStaticSceneDelta(input, *delta);
            }
            return modern->replaceStaticScene(input);
        }
        return render::publishStaticScene(*rhi, input, false, config.query.enableGBuffer);
    }
    template <class Edit> std::expected<void, core::Error> editGeometry(Edit&& edit) {
        if (closed || !staticScene || !hasBackend()) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"));
        }
        std::optional<core::Error> gpuError;
        std::optional<render::SceneWorldBounds> pendingBounds;
        std::optional<rhi::DirectionalLightingState> pendingLighting;
        auto result = edit(
            [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
                auto reject = [&](core::Error error) -> std::expected<void, StaticSceneError> {
                    gpuError = std::move(error);
                    return std::unexpected(
                        StaticSceneError{StaticSceneStage::Asset, {}, gpuError->message});
                };
                auto bounds = render::computeSceneWorldBounds(input);
                if (!bounds) {
                    return reject(bounds.error());
                }
                if (config.query.deferredLighting && activeDirectionalLight) {
                    auto lighting = buildLightingState(*activeDirectionalLight, *bounds);
                    if (!lighting) {
                        return reject(lighting.error());
                    }
                    pendingLighting = *lighting;
                }
                // Prepare fallible derived state before accepting the modern world candidate.
                if (auto ready = prepareSceneInput(input); !ready) {
                    return reject(ready.error());
                }
                if (!modern && pendingLighting) {
                    if (auto applied = rhi->setDirectionalLighting(*pendingLighting); !applied) {
                        return reject(applied.error());
                    }
                }
                pendingBounds = *bounds;
                return {};
            });
        if (!result) {
            if (gpuError) {
                return std::unexpected(std::move(*gpuError));
            }
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                result.error().message));
        }
        if (const auto input = staticScene->input()) {
            activeInstanceCount = static_cast<std::uint32_t>(input->draws.size());
        }
        if (pendingBounds) {
            activeSceneBounds = *pendingBounds;
        }
        if (pendingLighting) {
            activeLightingState = *pendingLighting;
        }
        return {};
    }
    // Runtime-owned snapshot: survives close and never aliases the rhi report.
    rhi::CapabilityReport report;
    std::optional<core::Error> frameError;
    bool closed = false;
    core::EndResult cachedClose;

    std::expected<void, core::Error> openWindow(rhi::QueryConfig& query) {
        if (!config.window) {
            return {};
        }
        auto opened = platform::Window::open(*config.window);
        if (!opened) {
            return std::unexpected(std::move(opened.error()));
        }
        window = std::move(*opened);
        std::vector<std::string> extensions;
        if (std::holds_alternative<rhi::ExplicitLoaderPath>(query.loader)) {
            extensions = {"VK_KHR_surface", "VK_KHR_win32_surface"};
        } else {
            auto required = window->requiredInstanceExtensions();
            if (!required) {
                return std::unexpected(std::move(required.error()));
            }
            extensions = std::move(*required);
        }
        const auto size = window->framebufferSize();
        if (size.width <= 0 || size.height <= 0) {
            return std::unexpected(makeError(
                core::ErrorCategory::InitializationFailed,
                core::ErrorStage::Capability,
                "window has no drawable framebuffer"));
        }
        query.presentation = rhi::Win32Presentation{
            window->nativeWin32Handle(),
            std::move(extensions),
            static_cast<std::uint32_t>(size.width),
            static_cast<std::uint32_t>(size.height),
            config.presentMode};
        return {};
    }

    void closeWindow(const std::vector<core::ResidualResource>& retained) noexcept {
        if (std::ranges::any_of(retained, [](const auto& resource) {
                return resource.kind == core::ResourceKind::Presentation;
            })) {
            // The surface still uses the HWND. The quarantined process keeps it until exit.
            (void)window.release();
        } else {
            window.reset();
        }
    }
};

RuntimeSession::RuntimeSession(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeSession::~RuntimeSession() {
    // Always join background workers before touching RHI, window, or diagnostics.
    m_impl->shutdownEnvironmentWorkers();
    // Fallback release keeps window and diagnostics alive until RHI is destroyed.
    if (m_impl->window && m_impl->hasBackend()) {
        m_impl->closeWindow(m_impl->closeBackend().residualResources);
    }
}

std::expected<std::unique_ptr<RuntimeSession>, StartFailure>
RuntimeSession::start(const RuntimeConfig& config) {
    if (const std::optional<core::Error> invalid = validateModeRequest(config);
        invalid.has_value()) {
        StartFailure failure;
        failure.endResult = rejectedStart(*invalid);
        // No rhi session exists here, so the report is a default value; its result must still
        // describe the rejection instead of claiming a successful query.
        failure.report.result = resultKindFor(invalid->category);
        return std::unexpected(std::move(failure));
    }

    const core::BuildInfo& build = core::buildInfo();
    auto diagnostics = core::DiagnosticSession::create(config.diagnostics, identityFor(build));
    if (!diagnostics.has_value()) {
        StartFailure failure;
        failure.endResult = rejectedStart(diagnostics.error());
        failure.report.result = resultKindFor(diagnostics.error().category);
        return std::unexpected(std::move(failure));
    }

    auto session = std::make_unique<Impl>();
    session->config = config;
    session->diagnostics = std::move(*diagnostics);

    auto query = config.query;
    if (query.enableGBuffer) {
        if (!query.presentationSpec) {
            const float exposureEV =
                query.deferredLighting ? query.deferredLighting->exposureEV : 0.F;
            query.presentationSpec = render::buildDeferredPresentationSpec(exposureEV);
        }
    }
    session->activeExposureEV = query.presentationSpec   ? query.presentationSpec->displayExposureEV
                                : query.deferredLighting ? query.deferredLighting->exposureEV
                                                         : 0.F;
    if (query.deferredLighting && query.deferredLighting->shadow) {
        session->activeLightingState.normalBias = query.deferredLighting->shadow->normalBias;
        session->activeLightingState.depthBias = query.deferredLighting->shadow->depthBias;
        session->activeLightingState.pcfRadiusTexels =
            query.deferredLighting->shadow->pcfRadiusTexels;
    }
    if (query.staticIndirect && query.staticIndirect->cullMode == rhi::StaticCullMode::CpuFrustum &&
        !query.staticIndirect->cpuCull) {
        query.staticIndirect->cpuCull = render::cullStaticSceneCpu;
    }
    if (config.staticAssetRoot) {
        query.enableStaticScene = true;
    }

    const auto failStart = [&](rhi::QueryFailure failure) -> StartFailure {
        core::RunSummaryInput summary;
        summary.runId = config.diagnostics.runId;
        summary.identity = identityFor(build);
        summary.primaryResult = resultKindFor(failure.error.category);
        summary.primaryError = failure.error;
        summary.cleanupErrors = failure.cleanupErrors;
        summary.resourcesReleased = failure.cleanupErrors.empty();
        summary.residualResources = failure.residualResources;
        session->report = failure.report;
        session->closeWindow(failure.residualResources);
        session->closed = true;

        StartFailure startFailure;
        startFailure.endResult = session->diagnostics->finish(summary);
        startFailure.report = failure.report;
        startFailure.diagnosticsAvailable = true;
        return startFailure;
    };

    if (auto opened = session->openWindow(query); !opened) {
        rhi::QueryFailure failure;
        failure.error = std::move(opened.error());
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(failStart(std::move(failure)));
    }

    if (query.enableGBuffer) {
        auto modern = detail::RuntimeRenderer::open(config, query, *session->diagnostics);
        if (!modern) {
            return std::unexpected(failStart(std::move(modern.error())));
        }
        session->modern = std::move(*modern);
        session->report = session->modern->report();
    } else {
        auto rhi = rhi::RhiSession::open(query, *session->diagnostics);
        if (!rhi) {
            return std::unexpected(failStart(std::move(rhi.error())));
        }
        session->rhi = std::move(*rhi);
        session->report = session->rhi->report();
    }

    // require_product is the only mode that turns a complete but insufficient query into a
    // failed start. inspect and development keep the product verdict inside the report.
    if (config.mode == QueryMode::RequireProduct && !session->report.productTargetSupported) {
        const bool apiUnsupported = !session->report.judgments.apiVersionSupported;
        const core::Error unmet = makeError(
            apiUnsupported ? core::ErrorCategory::ApiVersionUnsupported
                           : core::ErrorCategory::QueryFailed,
            core::ErrorStage::Capability,
            apiUnsupported ? "require_product needs a met 1.4 product target"
                           : "require_product did not satisfy required Vulkan 1.4 capabilities");

        const rhi::CloseResult closeResult = session->closeBackend();
        session->closeWindow(closeResult.residualResources);
        session->closed = true;

        core::RunSummaryInput summary;
        summary.runId = config.diagnostics.runId;
        summary.identity = identityFor(build);
        summary.primaryResult = resultKindFor(unmet.category);
        summary.primaryError = unmet;
        summary.cleanupErrors = closeResult.errors;
        summary.resourcesReleased = closeResult.resourcesReleased;
        summary.residualResources = closeResult.residualResources;
        const detail::EncodedCapability encoded =
            detail::encodeCapability(session->report, config.mode, config.diagnostics.runId, build);
        summary.capabilityJson = encoded.json;
        summary.capabilityEncodingError = encoded.error;

        StartFailure failure;
        failure.endResult = session->diagnostics->finish(summary);
        failure.report = session->report;
        failure.diagnosticsAvailable = true;
        return std::unexpected(std::move(failure));
    }

    if (config.staticAssetRoot ||
        (query.deferredLighting && query.deferredLighting->environmentLighting)) {
        const std::size_t workers = config.environmentWorkerCount.value_or(2u);
        auto pool = core::JobSystem::create(core::JobSystemConfig{workers, 64u, "ar-env"});
        if (!pool) {
            const rhi::CloseResult closeResult = session->closeBackend();
            session->closeWindow(closeResult.residualResources);
            session->closed = true;

            core::RunSummaryInput summary;
            summary.runId = config.diagnostics.runId;
            summary.identity = identityFor(build);
            summary.primaryResult = resultKindFor(pool.error().category);
            summary.primaryError = pool.error();
            summary.cleanupErrors = closeResult.errors;
            summary.resourcesReleased = closeResult.resourcesReleased;
            summary.residualResources = closeResult.residualResources;
            const detail::EncodedCapability encoded = detail::encodeCapability(
                session->report, config.mode, config.diagnostics.runId, build);
            summary.capabilityJson = encoded.json;
            summary.capabilityEncodingError = encoded.error;

            StartFailure failure;
            failure.endResult = session->diagnostics->finish(summary);
            failure.report = session->report;
            failure.diagnosticsAvailable = true;
            return std::unexpected(std::move(failure));
        }
        session->envJobs = std::move(*pool);
    }

    if (config.staticAssetRoot) {
        session->staticScene = std::make_unique<StaticSceneSession>(
            *config.staticAssetRoot, query.enableGBuffer, session->envJobs.get());
    }

    return std::unique_ptr<RuntimeSession>(new RuntimeSession(std::move(session)));
}

const rhi::CapabilityReport& RuntimeSession::report() const noexcept {
    return m_impl->report;
}

std::expected<FrameStatus, core::Error> RuntimeSession::presentFrame(
    rhi::FrameScreenshot* screenshot, const rhi::OverlayDrawList* overlay, bool pollEvents) {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (m_impl->frameError) {
        return std::unexpected(*m_impl->frameError);
    }
    auto& window = *m_impl->window;
    if (pollEvents) {
        window.pollEvents();
    }
    if (window.shouldClose()) {
        return FrameStatus::Closed;
    }
    const auto size = window.framebufferSize();
    if (window.isMinimized() || size.width <= 0 || size.height <= 0) {
        window.waitEvents(kWindowEventWaitSeconds);
        return window.shouldClose() ? FrameStatus::Closed : FrameStatus::Paused;
    }
    // Publish any completed async environment bake at frame boundary before rendering.
    static_cast<void>(pollStaticSceneUpdates());
    static_cast<void>(pollEnvironmentUpdates());
    if (m_impl->staticScene && !m_impl->staticScene->input()) {
        if (hasPendingStaticScene()) {
            window.waitEvents(kWindowEventWaitSeconds);
            return FrameStatus::Paused;
        }
        if (m_impl->sceneLoadError) {
            return std::unexpected(*m_impl->sceneLoadError);
        }
    }
    const auto presented = [&]() {
        if (m_impl->modern) {
            detail::FrameParams params{};
            params.width = static_cast<std::uint32_t>(size.width);
            params.height = static_cast<std::uint32_t>(size.height);
            params.camera = m_impl->activeCamera;
            params.lighting = m_impl->activeLightingState;
            params.exposureEV = m_impl->activeExposureEV;
            params.debugView = m_impl->activeDebugView;
            params.outputMode = m_impl->activeOutputMode;
            params.sky = m_impl->activeSkySettings;
            params.overlay = overlay;
            params.screenshot = screenshot;
            return m_impl->modern->presentFrame(params);
        }
        return m_impl->rhi->presentFrame(
            static_cast<std::uint32_t>(size.width),
            static_cast<std::uint32_t>(size.height),
            screenshot,
            overlay);
    }();
    if (!presented) {
        if (presented.error().stage != core::ErrorStage::Validation) {
            m_impl->frameError = presented.error();
        }
        return std::unexpected(presented.error());
    }
    if (*presented == rhi::PresentStatus::Retry) {
        window.waitEvents(kWindowEventWaitSeconds);
        return window.shouldClose() ? FrameStatus::Closed : FrameStatus::Paused;
    }
    if (screenshot && screenshot->rawProbes) {
        std::optional<render::StaticCamera> camera = m_impl->activeCamera;
        if (!camera && m_impl->staticScene) {
            if (const auto input = m_impl->staticScene->input()) {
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

std::expected<std::uint64_t, core::Error>
RuntimeSession::requestStaticScene(const std::filesystem::path& source, bool verifyRollback) {
    if (m_impl->closed || !m_impl->staticScene) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    auto pendingSource = source;
    auto request = m_impl->staticScene->requestOpen(source);
    if (!request) {
        const auto path = request.error().source.u8string();
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            std::string(path.begin(), path.end()) + ": " + request.error().message));
    }
    m_impl->pendingSceneSource = std::move(pendingSource);
    m_impl->pendingSceneVerifyRollback = verifyRollback;
    m_impl->sceneLoadError.reset();
    if (m_impl->diagnostics) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.scene.requested",
             "accepted scene request " + std::to_string(*request),
             std::nullopt}));
    }
    return *request;
}
bool RuntimeSession::hasPendingStaticScene() const noexcept {
    return !m_impl->closed && m_impl->staticScene && m_impl->staticScene->hasPendingOpen();
}
std::optional<core::Error> RuntimeSession::lastSceneLoadError() const {
    return m_impl->sceneLoadError;
}
std::expected<void, core::Error>
RuntimeSession::openStaticScene(const std::filesystem::path& source, bool verifyRollback) {
    auto request = requestStaticScene(source, verifyRollback);
    if (!request) {
        return std::unexpected(request.error());
    }
    while (hasPendingStaticScene()) {
        auto published = pollStaticSceneUpdates();
        if (!published) {
            return std::unexpected(published.error());
        }
        if (*published) {
            return {};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::unexpected(makeError(
        core::ErrorCategory::InvalidState,
        core::ErrorStage::Validation,
        "scene request cancelled"));
}

std::expected<bool, core::Error> RuntimeSession::pollStaticSceneUpdates() {
    if (m_impl->closed || !m_impl->staticScene || !m_impl->staticScene->hasPendingOpen()) {
        return false;
    }
    const auto source = m_impl->pendingSceneSource;
    const auto verifyRollback = m_impl->pendingSceneVerifyRollback;
    std::optional<core::Error> gpuError;
    std::optional<render::SceneWorldBounds> pendingBounds;
    std::optional<render::EffectiveDirectionalLight> pendingLight;
    auto opened = m_impl->staticScene->pollOpen(
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto bounds = render::computeSceneWorldBounds(input);
            if (!bounds) {
                gpuError = std::move(bounds.error());
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, source, gpuError->message});
            }
            auto effective = render::resolveDirectionalLight(
                input.directionalLight, m_impl->backendShadowsEnabled());
            if (!effective) {
                gpuError = std::move(effective.error());
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, source, gpuError->message});
            }
            std::optional<rhi::DirectionalLightingState> lightingState;
            if (m_impl->config.query.deferredLighting) {
                auto built = m_impl->buildLightingState(*effective, *bounds);
                if (!built) {
                    gpuError = std::move(built.error());
                    return std::unexpected(
                        StaticSceneError{StaticSceneStage::Asset, source, gpuError->message});
                }
                lightingState = *built;
            }
            auto ready =
                m_impl->modern
                    ? m_impl->modern->replaceStaticScene(input, verifyRollback)
                    : render::publishStaticScene(
                          *m_impl->rhi, input, verifyRollback, m_impl->config.query.enableGBuffer);
            if (!ready) {
                gpuError = std::move(ready.error());
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, source, gpuError->message});
            }
            if (lightingState) {
                if (m_impl->modern) {
                    m_impl->activeLightingState = *lightingState;
                    if (m_impl->diagnostics) {
                        static_cast<void>(m_impl->diagnostics->emit(
                            {core::LogLevel::Info,
                             "rhi",
                             "rhi.lighting.directional",
                             lightingState->shadowEnabled
                                 ? "directional lighting updated (shadows=on)"
                                 : "directional lighting updated (shadows=off)",
                             std::nullopt}));
                    }
                } else {
                    auto applied = m_impl->rhi->setDirectionalLighting(*lightingState);
                    if (!applied) {
                        gpuError = std::move(applied.error());
                        return std::unexpected(
                            StaticSceneError{StaticSceneStage::Asset, source, gpuError->message});
                    }
                }
            }
            pendingBounds = *bounds;
            pendingLight = *effective;
            return {};
        });
    if (!opened) {
        if (gpuError) {
            m_impl->sceneLoadError = std::move(*gpuError);
        } else {
            const auto path = opened.error().source.u8string();
            m_impl->sceneLoadError = makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                std::string(path.begin(), path.end()) + ": " + opened.error().message);
        }
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {core::LogLevel::Error,
                 "runtime",
                 "runtime.scene.failed",
                 m_impl->sceneLoadError->message,
                 std::nullopt}));
        }
        return std::unexpected(*m_impl->sceneLoadError);
    }
    if (!*opened) {
        return false;
    }
    m_impl->sceneLoadError.reset();
    if (const auto input = m_impl->staticScene->input()) {
        m_impl->activeCamera = input->camera;
        m_impl->activeInstanceCount = static_cast<std::uint32_t>(input->draws.size());
    }
    m_impl->activeSceneBounds = pendingBounds;
    m_impl->activeDirectionalLight = pendingLight;
    const std::uint64_t newGen = m_impl->staticScene->sceneGeneration();
    const std::uint64_t prevGen =
        m_impl->activeEnvSceneGeneration.exchange(newGen, std::memory_order_acq_rel);
    if (prevGen != newGen && m_impl->envStatus.state == EnvironmentLoadState::Loading) {
        if (m_impl->currentEnvCancel) {
            m_impl->currentEnvCancel->cancel();
        }
        {
            std::lock_guard<std::mutex> lock(m_impl->envMutex);
            m_impl->envMailbox.reset();
        }
        m_impl->envStatus.state = EnvironmentLoadState::Cancelled;
        m_impl->envStatus.errorStage.clear();
        m_impl->envStatus.errorMessage.clear();
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Info;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.cancelled";
            evt.message = "cancelled in-flight environment load on scene switch";
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
    }
    if (m_impl->diagnostics) {
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info,
             "runtime",
             "runtime.scene.ready",
             "candidate scene published",
             std::nullopt}));
    }
    return true;
}

std::expected<void, core::Error> RuntimeSession::setCamera(const render::StaticCamera& camera) {
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->staticScene) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    if (m_impl->modern) {
        if (auto valid = render::buildCameraData(camera, {1u, 1u}); !valid) {
            return std::unexpected(valid.error());
        }
    } else {
        auto frameView = render::buildFrameView(camera, m_impl->config.query.enableGBuffer);
        if (!frameView) {
            return std::unexpected(std::move(frameView.error()));
        }
        if (auto updated = m_impl->rhi->setFrameView(*frameView); !updated) {
            return updated;
        }
    }
    m_impl->activeCamera = camera;
    return {};
}

std::optional<render::StaticCamera> RuntimeSession::activeCamera() const noexcept {
    if (m_impl->closed) {
        return std::nullopt;
    }
    return m_impl->activeCamera;
}

std::expected<FrameInputSnapshot, core::Error> RuntimeSession::pollFrameInput() {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    auto& window = *m_impl->window;
    window.pollEvents();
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
RuntimeSession::setUiCapture(bool captureKeyboard, bool captureMouse) {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    m_impl->window->setUiCapture(captureKeyboard, captureMouse);
    return {};
}

std::expected<platform::InputState, core::Error> RuntimeSession::sampleCameraInput() {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->window->sampleInput(false);
}

std::expected<platform::InputState, core::Error> RuntimeSession::sampleWindowInput() {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->window->sampleInput(true);
}

std::expected<void, core::Error> RuntimeSession::setCursorMode(platform::CursorMode mode) {
    if (m_impl->closed || !m_impl->window) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (mode == platform::CursorMode::Disabled && !m_impl->window->isVisible()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "disabled cursor mode requires a visible window"));
    }
    m_impl->window->setCursorMode(mode);
    return {};
}

std::optional<platform::CursorMode> RuntimeSession::cursorMode() const noexcept {
    if (m_impl->closed || !m_impl->window) {
        return std::nullopt;
    }
    return m_impl->window->cursorMode();
}

std::expected<void, core::Error>
RuntimeSession::setDirectionalLight(const render::DirectionalLight& light) {
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->staticScene ||
        !m_impl->config.query.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting session is not active"));
    }
    if (auto valid = render::validateDirectionalLight(light); !valid) {
        return valid;
    }
    const bool shadowPipelineEnabled = m_impl->backendShadowsEnabled();
    if (!shadowPipelineEnabled && light.castShadows) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "directional shadows require the shadow pipeline to be enabled at startup"));
    }
    auto effective = render::resolveDirectionalLight(light, shadowPipelineEnabled);
    if (!effective) {
        return std::unexpected(std::move(effective.error()));
    }
    const render::SceneWorldBounds bounds =
        m_impl->activeSceneBounds.value_or(render::SceneWorldBounds{});
    auto state = m_impl->buildLightingState(*effective, bounds);
    if (!state) {
        return std::unexpected(std::move(state.error()));
    }
    if (m_impl->modern) {
        m_impl->activeLightingState = *state;
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {core::LogLevel::Info,
                 "rhi",
                 "rhi.lighting.directional",
                 state->shadowEnabled ? "directional lighting updated (shadows=on)"
                                      : "directional lighting updated (shadows=off)",
                 std::nullopt}));
        }
    } else {
        if (auto applied = m_impl->rhi->setDirectionalLighting(*state); !applied) {
            return applied;
        }
    }
    m_impl->activeDirectionalLight = *effective;
    if (!effective->castShadows && m_impl->activeDebugView == rhi::DebugViewMode::ShadowDepth) {
        if (!m_impl->modern) {
            static_cast<void>(m_impl->rhi->setDebugView(rhi::DebugViewMode::Final));
        }
        m_impl->activeDebugView = rhi::DebugViewMode::Final;
    }
    return {};
}

std::optional<render::DirectionalLight> RuntimeSession::activeDirectionalLight() const noexcept {
    if (m_impl->closed || !m_impl->activeDirectionalLight) {
        return std::nullopt;
    }
    const auto& eff = *m_impl->activeDirectionalLight;
    return render::DirectionalLight{eff.directionWorld, eff.color, eff.intensity, eff.castShadows};
}

bool RuntimeSession::shadowsAvailable() const noexcept {
    return !m_impl->closed && m_impl->backendShadowsEnabled() && m_impl->activeDirectionalLight &&
           m_impl->activeDirectionalLight->castShadows;
}

std::expected<void, core::Error> RuntimeSession::setExposureEV(float exposureEV) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (m_impl->modern) {
        if (!std::isfinite(exposureEV)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "exposureEV must be finite"));
        }
    } else {
        if (auto applied = m_impl->rhi->setExposureEV(exposureEV); !applied) {
            return applied;
        }
    }
    m_impl->activeExposureEV = exposureEV;
    return {};
}

float RuntimeSession::activeExposureEV() const noexcept {
    return m_impl->activeExposureEV;
}

std::expected<void, core::Error> RuntimeSession::setDebugView(rhi::DebugViewMode mode) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (mode == rhi::DebugViewMode::ShadowDepth && !shadowsAvailable()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "shadow depth view is unavailable while directional shadows are disabled"));
    }
    if (m_impl->modern) {
        if (static_cast<std::uint32_t>(mode) >= rhi::kDebugViewModeCount) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "unsupported debug view mode"));
        }
    } else {
        if (auto applied = m_impl->rhi->setDebugView(mode); !applied) {
            return applied;
        }
    }
    m_impl->activeDebugView = mode;
    return {};
}

rhi::DebugViewMode RuntimeSession::activeDebugView() const noexcept {
    return m_impl->activeDebugView;
}

std::expected<void, core::Error>
RuntimeSession::applyObservationSettings(const ObservationSettings& settings) {
    if (auto valid = validateObservationSettings(settings); !valid) {
        return valid;
    }
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->staticScene ||
        !m_impl->config.query.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "observation settings require an active deferred static scene session"));
    }
    const bool shadowPipelineEnabled = m_impl->backendShadowsEnabled();
    if (!shadowPipelineEnabled && settings.directionalLight.castShadows) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "preset enables shadows but this session started without directional shadows"));
    }
    if (settings.viewMode == rhi::DebugViewMode::ShadowDepth &&
        !settings.directionalLight.castShadows) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "preset selects shadow_depth view while shadows are disabled"));
    }

    // Build and validate all derived GPU inputs upfront before mutating live session state.
    auto frameView = render::buildFrameView(settings.camera, m_impl->config.query.enableGBuffer);
    if (!frameView) {
        return std::unexpected(std::move(frameView.error()));
    }
    auto effective =
        render::resolveDirectionalLight(settings.directionalLight, shadowPipelineEnabled);
    if (!effective) {
        return std::unexpected(std::move(effective.error()));
    }
    const render::SceneWorldBounds bounds =
        m_impl->activeSceneBounds.value_or(render::SceneWorldBounds{});
    auto lightingState = m_impl->buildLightingState(*effective, bounds);
    if (!lightingState) {
        return std::unexpected(std::move(lightingState.error()));
    }

    if (m_impl->modern) {
        if (auto valid = render::buildCameraData(settings.camera, {1u, 1u}); !valid) {
            return std::unexpected(valid.error());
        }
        if (!std::isfinite(settings.exposureEV)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "exposureEV must be finite"));
        }
        if (static_cast<std::uint32_t>(settings.viewMode) >= rhi::kDebugViewModeCount) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "unsupported debug view mode"));
        }
        m_impl->activeLightingState = *lightingState;
    } else {
        if (auto ok = m_impl->rhi->setFrameView(*frameView); !ok) {
            return ok;
        }
        if (auto ok = m_impl->rhi->setDirectionalLighting(*lightingState); !ok) {
            return ok;
        }
        if (auto ok = m_impl->rhi->setExposureEV(settings.exposureEV); !ok) {
            return ok;
        }
        if (auto ok = m_impl->rhi->setDebugView(settings.viewMode); !ok) {
            return ok;
        }
    }
    m_impl->activeCamera = settings.camera;
    m_impl->activeDirectionalLight = *effective;
    m_impl->activeExposureEV = settings.exposureEV;
    m_impl->activeDebugView = settings.viewMode;
    return {};
}

std::expected<ObservationSettings, core::Error>
RuntimeSession::captureObservationSettings(std::string name, std::string sceneRef) const {
    if (m_impl->closed || !m_impl->activeCamera) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active observation state to capture"));
    }
    ObservationSettings settings{};
    settings.version = kObservationSettingsVersion;
    settings.name = std::move(name);
    settings.sceneRef = std::move(sceneRef);
    settings.camera = *m_impl->activeCamera;
    settings.exposureEV = m_impl->activeExposureEV;
    settings.directionalLight =
        activeDirectionalLight().value_or(render::defaultDirectionalLight());
    settings.viewMode = m_impl->activeDebugView;
    if (auto valid = validateObservationSettings(settings); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    return settings;
}

std::expected<void, core::Error> RuntimeSession::setSceneOutputMode(rhi::SceneOutputMode mode) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (m_impl->modern) {
        m_impl->activeOutputMode = mode;
        return {};
    }
    return m_impl->rhi->setSceneOutputMode(mode);
}

rhi::SceneOutputMode RuntimeSession::sceneOutputMode() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return rhi::SceneOutputMode::Direct;
    }
    return m_impl->modern ? m_impl->activeOutputMode : m_impl->rhi->sceneOutputMode();
}

std::expected<rhi::ViewportSnapshot, core::Error>
RuntimeSession::configureViewport(rhi::ViewportRequest request) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern ? m_impl->modern->configureViewport(request)
                          : m_impl->rhi->configureViewport(request);
}

rhi::ViewportSnapshot RuntimeSession::viewportSnapshot() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return rhi::ViewportSnapshot{};
    }
    return m_impl->modern ? m_impl->modern->viewportSnapshot() : m_impl->rhi->viewportSnapshot();
}

std::expected<void, core::Error>
RuntimeSession::uploadOverlayFont(const rhi::OverlayFontAtlas& atlas) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern ? m_impl->modern->uploadOverlayFont(atlas)
                          : m_impl->rhi->uploadOverlayFont(atlas);
}

std::expected<rhi::OverlayTextureId, core::Error>
RuntimeSession::registerOverlayTexture(const rhi::OverlayTextureDesc& desc) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern ? m_impl->modern->registerOverlayTexture(desc)
                          : m_impl->rhi->registerOverlayTexture(desc);
}

std::expected<void, core::Error>
RuntimeSession::unregisterOverlayTexture(rhi::OverlayTextureId id) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern ? m_impl->modern->unregisterOverlayTexture(id)
                          : m_impl->rhi->unregisterOverlayTexture(id);
}

rhi::PresentMode RuntimeSession::activePresentMode() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return rhi::PresentMode::Fifo;
    }
    return m_impl->modern ? m_impl->modern->activePresentMode() : m_impl->rhi->activePresentMode();
}

rhi::CpuFrameTimings RuntimeSession::lastCpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return rhi::CpuFrameTimings{};
    }
    return m_impl->modern ? m_impl->modern->lastCpuTimings() : m_impl->rhi->lastCpuTimings();
}

rhi::GpuFrameTimings RuntimeSession::latestGpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        rhi::GpuFrameTimings unavailable{};
        unavailable.unavailableReason = "no active render session";
        return unavailable;
    }
    return m_impl->modern ? m_impl->modern->latestGpuTimings() : m_impl->rhi->latestGpuTimings();
}

std::vector<rhi::GpuFrameTimings> RuntimeSession::takeCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return {};
    }
    return m_impl->modern ? m_impl->modern->takeCompletedGpuTimings()
                          : m_impl->rhi->takeCompletedGpuTimings();
}

std::expected<std::vector<rhi::GpuFrameTimings>, core::Error>
RuntimeSession::drainCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern ? m_impl->modern->drainCompletedGpuTimings()
                          : m_impl->rhi->drainCompletedGpuTimings();
}

std::uint32_t RuntimeSession::activeInstanceCount() const noexcept {
    return m_impl->closed ? 0u : m_impl->activeInstanceCount;
}

render::WorldUploadStats RuntimeSession::lastWorldUpdateStats() const noexcept {
    return m_impl->modern ? m_impl->modern->lastWorldUpdateStats() : render::WorldUploadStats{};
}

std::uint64_t RuntimeSession::staticSceneUploadCount() const noexcept {
    if (m_impl->modern) {
        return m_impl->modern->staticSceneUploadCount();
    }
    return m_impl->rhi ? m_impl->rhi->staticSceneUploadCount() : m_impl->staticSceneUploadCount;
}

const SceneOutline& RuntimeSession::sceneOutline() const noexcept {
    static const SceneOutline kEmptyOutline{};
    if (m_impl->closed || !m_impl->staticScene) {
        return kEmptyOutline;
    }
    return m_impl->staticScene->sceneOutline();
}

std::uint64_t RuntimeSession::sceneOutlineBuildCount() const noexcept {
    if (m_impl->closed || !m_impl->staticScene) {
        return 0u;
    }
    return m_impl->staticScene->sceneOutlineBuildCount();
}

std::optional<SceneNodeDetails> RuntimeSession::findSceneNode(std::uint64_t id) const {
    if (m_impl->closed || !m_impl->staticScene) {
        return std::nullopt;
    }
    return m_impl->staticScene->findSceneNode(id);
}

std::optional<MaterialSnapshot> RuntimeSession::findNodeMaterial(std::uint64_t id) const {
    if (m_impl->closed || !m_impl->staticScene) {
        return std::nullopt;
    }
    return m_impl->staticScene->findNodeMaterial(id);
}

std::expected<MaterialSnapshot, core::Error>
RuntimeSession::updateNodeMaterial(const MaterialEditRequest& request) {
    if (m_impl->closed || !m_impl->staticScene || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    std::optional<core::Error> gpuError;
    auto updated = m_impl->staticScene->updateNodeMaterial(
        request,
        [&](const render::StaticRenderInput& input) -> std::expected<void, StaticSceneError> {
            auto ready = m_impl->prepareSceneInput(input);
            if (!ready) {
                gpuError = std::move(ready.error());
                return std::unexpected(
                    StaticSceneError{StaticSceneStage::Asset, {}, gpuError->message});
            }
            return {};
        });
    if (!updated) {
        if (gpuError) {
            return std::unexpected(std::move(*gpuError));
        }
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            updated.error().message));
    }
    return *updated;
}

std::expected<void, core::Error>
RuntimeSession::setNodeVisibility(std::uint64_t id, bool visible, bool castShadows) {
    return m_impl->editGeometry([&](const StaticSceneSession::PrepareRender& prepare) {
        return m_impl->staticScene->setNodeVisibility(id, visible, castShadows, prepare);
    });
}
std::expected<void, core::Error>
RuntimeSession::setNodeTransform(std::uint64_t id, const scene::Transform& transform) {
    return m_impl->editGeometry([&](const StaticSceneSession::PrepareRender& prepare) {
        return m_impl->staticScene->setNodeTransform(id, transform, prepare);
    });
}
std::expected<void, core::Error>
RuntimeSession::setNodeParent(std::uint64_t id, std::uint64_t parent, scene::ReparentMode mode) {
    return m_impl->editGeometry([&](const StaticSceneSession::PrepareRender& prepare) {
        return m_impl->staticScene->setNodeParent(id, parent, mode, prepare);
    });
}

core::LogRingSnapshot RuntimeSession::recentDiagnostics(
    std::optional<core::LogLevel> minLevel, std::size_t maxEntries) const {
    if (!m_impl->diagnostics) {
        return core::LogRingSnapshot{};
    }
    return m_impl->diagnostics->recentEntries(minLevel, maxEntries);
}

std::expected<void, core::Error> RuntimeSession::emitDiagnostic(const core::Event& event) {
    if (m_impl->closed || !m_impl->diagnostics) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "diagnostic session is not active"));
    }
    return m_impl->diagnostics->emit(event);
}

std::expected<void, core::Error>
RuntimeSession::replaceEnvironment(const rhi::EnvironmentUpload& upload, bool verifyRollback) {
    if (!m_impl->hasBackend() || m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active render session",
                {}});
    }
    return m_impl->modern ? m_impl->modern->replaceEnvironment(upload, verifyRollback)
                          : m_impl->rhi->replaceEnvironment(upload, verifyRollback);
}

std::expected<EnvironmentRequestId, core::Error>
RuntimeSession::requestEnvironment(const EnvironmentRequest& request) {
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->envJobs ||
        !m_impl->config.query.deferredLighting ||
        !m_impl->config.query.deferredLighting->environmentLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "async environment pipeline is not enabled"));
    }
    // RHI validates test-hook gating on verifyUploadRollback when replaceEnvironment executes.
    const auto failImmediate = [&](const char* stage, const std::string& message) {
        m_impl->envStatus.state = EnvironmentLoadState::Failed;
        m_impl->envStatus.errorStage = stage;
        m_impl->envStatus.errorMessage = message;
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.failed";
            evt.message = std::string("stage=") + stage + " " + message;
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments, core::ErrorStage::Validation, message));
    };

    if (request.applySkySettings) {
        const auto& sky = *request.applySkySettings;
        if (!std::isfinite(sky.intensity) || sky.intensity < 0.F || sky.intensity > 64.F ||
            !std::isfinite(sky.rotationRadians)) {
            return failImmediate(
                "validate",
                "sky settings intensity must be in [0, 64] and rotation must be finite");
        }
        if (sky.renderSkybox && m_impl->config.query.deferredLighting->skyboxFragment.empty()) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "skybox rendering requires skybox fragment shader to be configured"));
        }
    }

    std::filesystem::path resolvedHdrPath;
    std::string label;
    if (request.kind == EnvironmentSourceKind::HdrFile) {
        const std::string rawUtf8 = pathToUtf8(request.hdrPath);
        if (request.hdrPath.empty() || rawUtf8.find('\0') != std::string::npos) {
            return failImmediate("decode", "environment HDR path is empty or invalid");
        }
        if (!hasHdrExtension(request.hdrPath)) {
            return failImmediate(
                "decode", rawUtf8 + ": environment file must have a .hdr extension");
        }
        if (request.hdrPath.is_relative()) {
            if (hasParentTraversal(request.hdrPath)) {
                return failImmediate(
                    "decode", rawUtf8 + ": relative HDR path cannot traverse parent directories");
            }
            if (m_impl->config.staticAssetRoot) {
                std::error_code ec;
                const auto rootCanon =
                    std::filesystem::weakly_canonical(*m_impl->config.staticAssetRoot, ec);
                const auto candCanon = std::filesystem::weakly_canonical(
                    *m_impl->config.staticAssetRoot / request.hdrPath, ec);
                if (ec || !pathWithinRoot(candCanon, rootCanon)) {
                    return failImmediate(
                        "decode", rawUtf8 + ": HDR path escapes configured asset root");
                }
                resolvedHdrPath = candCanon;
            } else {
                resolvedHdrPath = request.hdrPath;
            }
        } else {
            resolvedHdrPath = request.hdrPath;
        }
        label = pathToUtf8(resolvedHdrPath.filename());
    } else {
        label = presetLabel(request.preset);
    }

    if (m_impl->currentEnvCancel) {
        m_impl->currentEnvCancel->cancel();
    }
    m_impl->currentEnvCancel.emplace();
    const core::CancelToken cancelToken = m_impl->currentEnvCancel->token();
    const EnvironmentRequestId reqId =
        m_impl->latestEnvRequestId.fetch_add(1u, std::memory_order_acq_rel) + 1u;
    const std::uint64_t sceneGen = m_impl->activeEnvSceneGeneration.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(m_impl->envMutex);
        m_impl->envMailbox.reset();
    }
    m_impl->envStatus.state = EnvironmentLoadState::Loading;
    m_impl->envStatus.latestRequestId = reqId;
    m_impl->envStatus.errorStage.clear();
    m_impl->envStatus.errorMessage.clear();

    Impl* impl = m_impl.get();
    const EnvironmentSourceKind kind = request.kind;
    const render::EnvironmentPreset preset = request.preset;
    const render::EnvironmentBakeSettings bakeSettings = request.bakeSettings;
    const std::optional<rhi::SkySettings> applySky = request.applySkySettings;
    const bool verifyRollback = request.verifyUploadRollback;

    auto submitted = m_impl->envJobs->submit(
        [impl,
         reqId,
         sceneGen,
         kind,
         preset,
         resolvedHdrPath,
         label,
         bakeSettings,
         applySky,
         verifyRollback](const core::CancelToken& token) {
            const auto stale = [&]() noexcept {
                return token.cancelled() || impl->envShuttingDown.load(std::memory_order_acquire) ||
                       impl->latestEnvRequestId.load(std::memory_order_acquire) != reqId ||
                       impl->activeEnvSceneGeneration.load(std::memory_order_acquire) != sceneGen;
            };
            if (stale()) {
                return;
            }

            Impl::CompletedEnvironment completed{};
            completed.requestId = reqId;
            completed.sceneGeneration = sceneGen;
            completed.sourceLabel = label;
            completed.applySkySettings = applySky;
            completed.verifyUploadRollback = verifyRollback;

            std::expected<render::BakedEnvironment, core::Error> baked = std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                "uninitialized environment bake"));

            if (kind == EnvironmentSourceKind::HdrFile) {
                const auto decodeStart = std::chrono::steady_clock::now();
                auto decoded = assets::decodeHdrFile(resolvedHdrPath);
                const auto decodeEnd = std::chrono::steady_clock::now();
                completed.decodeMs =
                    std::chrono::duration<double, std::milli>(decodeEnd - decodeStart).count();
                if (stale()) {
                    return;
                }
                if (!decoded) {
                    completed.errorStage = "decode";
                    completed.errorMessage = decoded.error().message;
                    std::lock_guard<std::mutex> lock(impl->envMutex);
                    if (!stale()) {
                        impl->envMailbox = std::move(completed);
                    }
                    return;
                }
                completed.sourceWidth = decoded->sourceWidth;
                completed.sourceHeight = decoded->sourceHeight;
                completed.downscaled = decoded->downscaled;
                const auto bakeStart = std::chrono::steady_clock::now();
                baked = render::bakeEnvironment(*decoded, bakeSettings, token);
                const auto bakeEnd = std::chrono::steady_clock::now();
                completed.bakeMs =
                    std::chrono::duration<double, std::milli>(bakeEnd - bakeStart).count();
            } else {
                const auto bakeStart = std::chrono::steady_clock::now();
                baked = render::bakePresetEnvironment(preset, bakeSettings, token);
                const auto bakeEnd = std::chrono::steady_clock::now();
                completed.bakeMs =
                    std::chrono::duration<double, std::milli>(bakeEnd - bakeStart).count();
            }

            if (stale()) {
                return;
            }
            if (!baked) {
                completed.errorStage = "bake";
                completed.errorMessage = baked.error().message;
                std::lock_guard<std::mutex> lock(impl->envMutex);
                if (!stale()) {
                    impl->envMailbox = std::move(completed);
                }
                return;
            }
            completed.packed = render::packBakedEnvironment(*baked);
            if (stale()) {
                return;
            }
            std::lock_guard<std::mutex> lock(impl->envMutex);
            if (!stale()) {
                impl->envMailbox = std::move(completed);
            }
        },
        cancelToken);
    if (!submitted) {
        m_impl->envStatus.state = EnvironmentLoadState::Failed;
        m_impl->envStatus.errorStage = "schedule";
        m_impl->envStatus.errorMessage = submitted.error().message;
        return std::unexpected(std::move(submitted.error()));
    }
    return reqId;
}

bool RuntimeSession::pollEnvironmentUpdates() {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return false;
    }
    std::optional<Impl::CompletedEnvironment> item;
    {
        std::lock_guard<std::mutex> lock(m_impl->envMutex);
        item = std::exchange(m_impl->envMailbox, std::nullopt);
    }
    if (!item) {
        return false;
    }
    if (item->cancelled ||
        item->requestId != m_impl->latestEnvRequestId.load(std::memory_order_acquire) ||
        item->sceneGeneration != m_impl->activeEnvSceneGeneration.load(std::memory_order_acquire)) {
        return false;
    }
    if (!item->packed) {
        m_impl->envStatus.state = EnvironmentLoadState::Failed;
        m_impl->envStatus.lastDecodeMs = item->decodeMs;
        m_impl->envStatus.lastBakeMs = item->bakeMs;
        m_impl->envStatus.errorStage = item->errorStage;
        m_impl->envStatus.errorMessage = item->errorMessage;
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.failed";
            evt.message = "stage=" + item->errorStage + " " + item->errorMessage;
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
        return true;
    }

    AR_PROFILE_SCOPE_N("Environment.Publish");
    const auto publishStart = std::chrono::steady_clock::now();
    std::expected<void, core::Error> published{};
    if (m_impl->modern) {
        if (item->applySkySettings && (!std::isfinite(item->applySkySettings->intensity) ||
                                       item->applySkySettings->intensity < 0.F ||
                                       !std::isfinite(item->applySkySettings->rotationRadians))) {
            published = std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "invalid sky settings"));
        } else {
            published = m_impl->modern->replaceEnvironment(
                item->packed->uploadView(), item->verifyUploadRollback);
            if (published && item->applySkySettings) {
                m_impl->activeSkySettings = *item->applySkySettings;
            }
        }
    } else {
        published = m_impl->rhi->replaceEnvironment(
            item->packed->uploadView(), item->verifyUploadRollback, item->applySkySettings);
    }
    const auto publishEnd = std::chrono::steady_clock::now();
    const double publishMs =
        std::chrono::duration<double, std::milli>(publishEnd - publishStart).count();

    if (!published) {
        m_impl->envStatus.state = EnvironmentLoadState::Failed;
        m_impl->envStatus.lastDecodeMs = item->decodeMs;
        m_impl->envStatus.lastBakeMs = item->bakeMs;
        m_impl->envStatus.lastPublishMs = publishMs;
        m_impl->envStatus.errorStage = "upload";
        m_impl->envStatus.errorMessage = published.error().message;
        if (m_impl->diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.failed";
            evt.message = "stage=upload " + published.error().message;
            static_cast<void>(m_impl->diagnostics->emit(evt));
        }
        return true;
    }

    m_impl->envStatus.state = EnvironmentLoadState::Applied;
    m_impl->envStatus.activeRequestId = item->requestId;
    m_impl->envStatus.sourceLabel = item->sourceLabel;
    m_impl->envStatus.activeIdentity = item->packed->bakeIdentity;
    m_impl->envStatus.sourceWidth = item->sourceWidth;
    m_impl->envStatus.sourceHeight = item->sourceHeight;
    m_impl->envStatus.downscaled = item->downscaled;
    m_impl->envStatus.lastDecodeMs = item->decodeMs;
    m_impl->envStatus.lastBakeMs = item->bakeMs;
    m_impl->envStatus.lastPublishMs = publishMs;
    m_impl->envStatus.errorStage.clear();
    m_impl->envStatus.errorMessage.clear();
    if (m_impl->diagnostics) {
        core::Event evt{};
        evt.level = core::LogLevel::Info;
        evt.module = "runtime";
        evt.eventId = "runtime.environment.applied";
        evt.message = "source=" + item->sourceLabel +
                      " decode_ms=" + std::to_string(item->decodeMs) +
                      " bake_ms=" + std::to_string(item->bakeMs) +
                      " publish_ms=" + std::to_string(publishMs) +
                      (item->downscaled ? " downscaled=true" : " downscaled=false");
        static_cast<void>(m_impl->diagnostics->emit(evt));
    }
    return true;
}

EnvironmentStatus RuntimeSession::environmentStatus() const noexcept {
    return m_impl->envStatus;
}

std::expected<void, core::Error> RuntimeSession::setSkySettings(const rhi::SkySettings& settings) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (m_impl->modern) {
        if (!std::isfinite(settings.intensity) || settings.intensity < 0.F ||
            !std::isfinite(settings.rotationRadians)) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "sky settings intensity must be non-negative finite and rotation must be finite"));
        }
        m_impl->activeSkySettings = settings;
        return {};
    }
    return m_impl->rhi->setSkySettings(settings);
}

rhi::SkySettings RuntimeSession::activeSkySettings() const noexcept {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return {};
    }
    return m_impl->modern ? m_impl->activeSkySettings : m_impl->rhi->activeSkySettings();
}

std::expected<void, core::Error>
RuntimeSession::saveStaticScene(const std::filesystem::path& destination) const {
    if (m_impl->closed || !m_impl->staticScene) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    if (auto saved = m_impl->staticScene->save(destination); !saved) {
        return std::unexpected(makeError(
            core::ErrorCategory::OutputFailed, core::ErrorStage::Output, saved.error().message));
    }
    return {};
}

core::EndResult RuntimeSession::close() {
    if (m_impl->closed) {
        return m_impl->cachedClose;
    }

    // Strict ordered teardown: cancel & join background workers -> clear mailbox -> close GPU ->
    // close window -> finish diagnostics.
    m_impl->shutdownEnvironmentWorkers();

    const rhi::CloseResult closeResult = m_impl->closeBackend();
    m_impl->closeWindow(closeResult.residualResources);

    const core::BuildInfo& build = core::buildInfo();
    core::RunSummaryInput summary;
    summary.runId = m_impl->config.diagnostics.runId;
    summary.identity = identityFor(build);
    summary.primaryError = m_impl->frameError;
    summary.primaryResult = summary.primaryError ? resultKindFor(summary.primaryError->category)
                                                 : core::ResultKind::Success;
    summary.cleanupErrors = closeResult.errors;
    summary.resourcesReleased = closeResult.resourcesReleased;
    summary.residualResources = closeResult.residualResources;

    // A complete query always produces an embedded capability object; an encoding failure is
    // reported explicitly instead of silently passing nullopt.
    const detail::EncodedCapability encoded = detail::encodeCapability(
        m_impl->report, m_impl->config.mode, m_impl->config.diagnostics.runId, build);
    summary.capabilityJson = encoded.json;
    summary.capabilityEncodingError = encoded.error;

    m_impl->cachedClose = m_impl->diagnostics->finish(summary);
    m_impl->closed = true;
    return m_impl->cachedClose;
}

} // namespace ar::runtime
