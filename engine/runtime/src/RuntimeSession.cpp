#include "runtime/RuntimeSession.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>
#include <thread>

#include "CapabilityJson.h"
#include "RuntimeRenderer.h"
#include "SceneCoordinator.h"
#include "AssetCoordinator.h"
#include "FrameCoordinator.h"
#include "core/BuildInfo.h"
#include "core/Diagnostics.h"
#include "core/Error.h"
#include "core/JobSystem.h"
#include "core/Profile.h"
#include "render/lighting/DirectionalShadow.h"
#include "render/lighting/EnvironmentLighting.h"
#include "render/presentation/PresentationSpec.h"
#include "render/frame/ViewPreparation.h"
#include "render/scene/StaticSceneVisibility.h"
#include "rhi/Capabilities.h"
#include "rhi/Query.h"
#include "runtime/RuntimeConfig.h"
#include "runtime/StaticSceneSession.h"

namespace ar::runtime {
namespace {

constexpr std::uint32_t kApiVersion1_3 = rhi::makeApiVersion(1, 3);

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

bool isQueryOnly(const QueryConfig& query) noexcept {
    return !query.createGraphicsDevice && !query.presentation && !query.triangleShaders &&
           !query.enableScreenshot && !query.enableSetBinding && !query.enableSetBindingSample &&
           !query.verifyBindingRetirement && !query.enableStaticScene && !query.enableGBuffer &&
           !query.enableDescriptorHeap && !query.gpuDriven && !query.staticIndirect &&
           !query.deferredLighting && !query.overlayShaders && !query.presentationSpec;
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

} // namespace

struct RuntimeSession::Impl {
    RuntimeConfig config;
    std::unique_ptr<core::DiagnosticSession> diagnostics;
    detail::FrameCoordinator frames;
    std::unique_ptr<rhi::CapabilityQuerySession> querySession;
    std::unique_ptr<detail::RuntimeRenderer> modern;
    std::unique_ptr<core::JobSystem> assetJobs; // Shared by scene imports and environment work.
    detail::AssetCoordinator assets;
    detail::SceneCoordinator scenes;

    [[nodiscard]] bool hasBackend() const noexcept {
        return modern != nullptr || querySession != nullptr;
    }
    // Scene edits that publish render data share this precondition. Read-only queries,
    // local renames and persistence keep their weaker requirements.
    [[nodiscard]] std::expected<void, core::Error> requireSceneSession() const {
        if (closed || !scenes.hasSession()) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"));
        }
        return {};
    }
    [[nodiscard]] std::expected<void, core::Error> requireSceneEdit() const {
        if (closed || !scenes.hasSession() || !hasBackend()) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active static scene session"));
        }
        return {};
    }
    template <typename Fn> auto withSceneEdit(Fn&& fn) {
        using Result = std::invoke_result_t<Fn, detail::SceneCoordinator&>;
        if (auto ready = requireSceneEdit(); !ready) {
            return Result(std::unexpected(std::move(ready.error())));
        }
        return std::forward<Fn>(fn)(scenes);
    }
    template <typename Fn> auto withSceneSession(Fn&& fn) {
        using Result = std::invoke_result_t<Fn, detail::SceneCoordinator&>;
        if (auto ready = requireSceneSession(); !ready) {
            return Result(std::unexpected(std::move(ready.error())));
        }
        return std::forward<Fn>(fn)(scenes);
    }

    [[nodiscard]] bool backendShadowsEnabled() const noexcept {
        return modern != nullptr && modern->shadowMappingEnabled();
    }
    [[nodiscard]] rhi::CloseResult closeBackend() {
        if (modern) {
            staticSceneUploadCount = modern->staticSceneUploadCount();
            auto res = modern->close();
            modern.reset();
            return res;
        }
        if (querySession) {
            auto res = querySession->close();
            querySession.reset();
            return res;
        }
        return {};
    }
    std::uint64_t staticSceneUploadCount = 0;

    void shutdownEnvironmentWorkers() noexcept {
        assets.close(scenes);
        if (assetJobs) {
            assetJobs->stopAccepting();
            assetJobs->shutdown();
            assetJobs.reset();
        }
    }

    std::expected<render::DirectionalLightingState, core::Error> buildLightingState(
        const render::EffectiveDirectionalLight& effective,
        const render::SceneWorldBounds& bounds) const {
        render::DirectionalLightingState state{};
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
    std::expected<void, core::Error> prepareSceneInput(
        const render::StaticRenderInput& input, const render::StaticSceneDelta* delta) {
        if (!modern) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active render backend"));
        }
        return delta ? modern->applyStaticSceneDelta(input, *delta)
                     : modern->replaceStaticScene(input);
    }
    detail::SceneCoordinator::Prepare scenePrepare() {
        return [this](
                   const render::StaticRenderInput& input,
                   const render::StaticSceneDelta* delta,
                   bool full,
                   bool verifyRollback) -> std::expected<detail::ScenePublication, core::Error> {
            auto publication = scenes.published();
            auto bounds = render::computeSceneWorldBounds(input);
            if (!bounds) {
                return std::unexpected(bounds.error());
            }
            publication.bounds = *bounds;
            publication.instanceCount = static_cast<std::uint32_t>(input.draws.size());
            if (full) {
                auto effective = render::resolveDirectionalLight(
                    input.directionalLight, backendShadowsEnabled());
                if (!effective) {
                    return std::unexpected(effective.error());
                }
                publication.camera = input.camera;
                publication.light = *effective;
            }
            if (config.query.deferredLighting && publication.light) {
                auto lighting = buildLightingState(*publication.light, *bounds);
                if (!lighting) {
                    return std::unexpected(lighting.error());
                }
                publication.lighting = *lighting;
            }
            auto ready = full ? (modern ? modern->replaceStaticScene(input, verifyRollback)
                                        : std::unexpected(makeError(
                                              core::ErrorCategory::InvalidState,
                                              core::ErrorStage::Capability,
                                              "no active render backend")))
                              : prepareSceneInput(input, delta);
            if (!ready) {
                return std::unexpected(ready.error());
            }
            if (config.query.deferredLighting && publication.light && full && diagnostics) {
                static_cast<void>(diagnostics->emit(
                    {core::LogLevel::Info,
                     "rhi",
                     "rhi.lighting.directional",
                     publication.lighting.shadowEnabled
                         ? "directional lighting updated (shadows=on)"
                         : "directional lighting updated (shadows=off)",
                     std::nullopt}));
            }
            return publication;
        };
    }
    // Runtime-owned snapshot: survives close and never aliases the rhi report.
    rhi::CapabilityReport report;
    bool closed = false;
    core::EndResult cachedClose;
};

RuntimeSession::RuntimeSession(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

RuntimeSession::~RuntimeSession() {
    // Always join background workers before touching RHI, window, or diagnostics.
    m_impl->shutdownEnvironmentWorkers();
    // Fallback release keeps window and diagnostics alive until RHI is destroyed.
    if (m_impl->frames.hasWindow() && m_impl->hasBackend()) {
        m_impl->frames.closeWindow(m_impl->closeBackend().residualResources);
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
    session->frames.acceptExposure(
        query.presentationSpec   ? query.presentationSpec->displayExposureEV
        : query.deferredLighting ? query.deferredLighting->exposureEV
                                 : 0.F);
    if (query.deferredLighting && query.deferredLighting->shadow) {
        auto initialLighting = session->scenes.published().lighting;
        initialLighting.normalBias = query.deferredLighting->shadow->normalBias;
        initialLighting.depthBias = query.deferredLighting->shadow->depthBias;
        initialLighting.pcfRadiusTexels = query.deferredLighting->shadow->pcfRadiusTexels;
        session->scenes.initializeLighting(initialLighting);
        render::DirectionalShadowSettings initialShadow{};
        initialShadow.mode = render::DirectionalShadowMode::Single;
        initialShadow.resolution = query.deferredLighting->shadow->resolution;
        initialShadow.normalBias = query.deferredLighting->shadow->normalBias;
        initialShadow.depthBias = query.deferredLighting->shadow->depthBias;
        initialShadow.pcfRadiusTexels = query.deferredLighting->shadow->pcfRadiusTexels;
        session->frames.acceptShadowSettings(initialShadow);
    } else {
        render::DirectionalShadowSettings disabledShadow{};
        disabledShadow.mode = render::DirectionalShadowMode::Off;
        session->frames.acceptShadowSettings(disabledShadow);
    }
    if (query.staticIndirect &&
        query.staticIndirect->cullMode == render::StaticCullMode::CpuFrustum &&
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
        session->frames.closeWindow(failure.residualResources);
        session->closed = true;

        StartFailure startFailure;
        startFailure.endResult = session->diagnostics->finish(summary);
        startFailure.report = failure.report;
        startFailure.diagnosticsAvailable = true;
        return startFailure;
    };

    if (auto opened = session->frames.openWindow(config, query); !opened) {
        rhi::QueryFailure failure;
        failure.error = std::move(opened.error());
        failure.report.result = resultKindFor(failure.error.category);
        return std::unexpected(failStart(std::move(failure)));
    }

    if (isQueryOnly(query)) {
        const rhi::CapabilityQuery capQuery{
            query.loader, query.requestedApi, query.device, query.requiredDeviceExtensions};
        auto opened = rhi::CapabilityQuerySession::open(capQuery, *session->diagnostics);
        if (!opened) {
            return std::unexpected(failStart(std::move(opened.error())));
        }
        session->querySession = std::move(*opened);
        session->report = session->querySession->report();
    } else {
        auto modern = detail::RuntimeRenderer::open(config, query, *session->diagnostics);
        if (!modern) {
            return std::unexpected(failStart(std::move(modern.error())));
        }
        session->modern = std::move(*modern);
        session->report = session->modern->report();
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
        session->frames.closeWindow(closeResult.residualResources);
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
            session->frames.closeWindow(closeResult.residualResources);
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
        session->assetJobs = std::move(*pool);
    }

    session->assets.initialize(
        session->config, session->assetJobs.get(), session->diagnostics.get());

    if (config.staticAssetRoot) {
        session->scenes.initialize(
            *config.staticAssetRoot, query.enableGBuffer, session->assetJobs.get());
    }

    return std::unique_ptr<RuntimeSession>(new RuntimeSession(std::move(session)));
}

const rhi::CapabilityReport& RuntimeSession::report() const noexcept {
    return m_impl->report;
}

std::expected<FrameStatus, core::Error>
RuntimeSession::presentFrame(const PresentFrameRequest& request) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.presentFrame(
        {m_impl->modern.get()},
        m_impl->scenes,
        m_impl->assets,
        [&] {
            static_cast<void>(pollStaticSceneUpdates());
            static_cast<void>(pollEnvironmentUpdates());
        },
        request);
}

std::expected<FrameStatus, core::Error> RuntimeSession::presentFrame(
    render::FrameScreenshot* screenshot, const render::OverlayDrawList* overlay, bool pollEvents) {
    return presentFrame(
        PresentFrameRequest{
            .screenshot = screenshot,
            .overlay = overlay,
            .pollPolicy =
                pollEvents ? EventPollPolicy::PollAtEntry : EventPollPolicy::AlreadyPolled,
        });
}

std::expected<std::uint64_t, core::Error>
RuntimeSession::requestStaticScene(const std::filesystem::path& source, bool verifyRollback) {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    auto request = m_impl->scenes.requestOpen(source, verifyRollback);
    if (!request) {
        return std::unexpected(request.error());
    }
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
    return !m_impl->closed && m_impl->scenes.hasPendingOpen();
}
std::optional<core::Error> RuntimeSession::lastSceneLoadError() const {
    return m_impl->scenes.lastError();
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
    if (m_impl->closed || !m_impl->scenes.hasSession() || !m_impl->scenes.hasPendingOpen()) {
        return false;
    }
    auto opened = m_impl->scenes.pollOpen(m_impl->scenePrepare());
    if (!opened) {
        if (m_impl->diagnostics) {
            static_cast<void>(m_impl->diagnostics->emit(
                {core::LogLevel::Error,
                 "runtime",
                 "runtime.scene.failed",
                 opened.error().message,
                 std::nullopt}));
        }
        return std::unexpected(opened.error());
    }
    if (!*opened) {
        return false;
    }
    m_impl->assets.scenePublished(m_impl->scenes.generation());
    m_impl->frames.clearFrozenShadowFrustum();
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

std::expected<void, core::Error>
RuntimeSession::setCamera(const render::StaticCamera& camera, bool cameraCut) {
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->scenes.hasSession()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    if (!m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render backend"));
    }
    if (auto valid = render::buildCameraData(camera, {1u, 1u}); !valid) {
        return std::unexpected(valid.error());
    }
    m_impl->scenes.acceptCamera(camera);
    if (cameraCut) {
        m_impl->frames.requestCameraCut();
    }
    return {};
}

void RuntimeSession::notifyCameraCut() noexcept {
    if (m_impl != nullptr && !m_impl->closed) {
        m_impl->frames.requestCameraCut();
    }
}

std::optional<render::StaticCamera> RuntimeSession::activeCamera() const noexcept {
    if (m_impl->closed) {
        return std::nullopt;
    }
    return m_impl->scenes.published().camera;
}

void RuntimeSession::cancelCloseRequest() noexcept {
    if (m_impl && !m_impl->closed) {
        m_impl->frames.cancelCloseRequest();
    }
}

InputFrameScope::InputFrameScope(
    RuntimeSession& session, std::uint64_t inputCycle, FrameInputSnapshot input) noexcept
    : m_session(&session), m_inputCycle(inputCycle), m_input(std::move(input)) {}

InputFrameScope::InputFrameScope(InputFrameScope&& other) noexcept
    : m_session(std::exchange(other.m_session, nullptr)),
      m_inputCycle(std::exchange(other.m_inputCycle, 0u)), m_input(std::move(other.m_input)) {}

InputFrameScope& InputFrameScope::operator=(InputFrameScope&& other) noexcept {
    if (this != &other) {
        finishWithoutPresent();
        m_session = std::exchange(other.m_session, nullptr);
        m_inputCycle = std::exchange(other.m_inputCycle, 0u);
        m_input = std::move(other.m_input);
    }
    return *this;
}

InputFrameScope::~InputFrameScope() noexcept {
    finishWithoutPresent();
}

bool InputFrameScope::active() const noexcept {
    return m_session != nullptr && m_inputCycle != 0u &&
           m_session->isInputCycleActive(m_inputCycle);
}

void InputFrameScope::finishWithoutPresent() noexcept {
    if (m_session != nullptr) {
        auto* session = std::exchange(m_session, nullptr);
        const std::uint64_t cycle = std::exchange(m_inputCycle, 0u);
        session->finishInputCycle(cycle);
    }
}

std::expected<FrameStatus, core::Error> InputFrameScope::present(
    render::FrameScreenshot* screenshot, const render::OverlayDrawList* overlay) {
    if (m_session == nullptr || m_inputCycle == 0u) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "InputFrameScope is empty or already presented"));
    }
    auto* session = std::exchange(m_session, nullptr);
    const std::uint64_t cycle = std::exchange(m_inputCycle, 0u);
    return session->presentInputCycle(cycle, screenshot, overlay);
}

bool RuntimeSession::isInputCycleActive(std::uint64_t cycle) const noexcept {
    return m_impl && !m_impl->closed && m_impl->frames.isInputCycleActive(cycle);
}

void RuntimeSession::finishInputCycle(std::uint64_t cycle) noexcept {
    if (m_impl && !m_impl->closed) {
        m_impl->frames.finishInputCycle(cycle);
    }
}

std::expected<FrameStatus, core::Error> RuntimeSession::presentInputCycle(
    std::uint64_t cycle,
    render::FrameScreenshot* screenshot,
    const render::OverlayDrawList* overlay) {
    if (!m_impl || m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    if (!m_impl->frames.isInputCycleActive(cycle)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "InputFrameScope is stale; its input cycle has already ended"));
    }
    return presentFrame(
        PresentFrameRequest{
            .screenshot = screenshot,
            .overlay = overlay,
            .pollPolicy = EventPollPolicy::AlreadyPolled,
        });
}

std::expected<FrameInputSnapshot, core::Error> RuntimeSession::pollFrameInput() {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.pollFrameInput();
}
std::expected<InputFrameScope, core::Error> RuntimeSession::beginInputFrame() {
    auto snapshot = pollFrameInput();
    if (!snapshot) {
        return std::unexpected(std::move(snapshot.error()));
    }
    return InputFrameScope(*this, m_impl->frames.activeInputCycle(), std::move(*snapshot));
}
void RuntimeSession::finishFrameWithoutPresent() noexcept {
    if (!m_impl->closed) {
        m_impl->frames.finishFrameWithoutPresent();
    }
}
std::expected<void, core::Error> RuntimeSession::setUiCapture(bool keyboard, bool mouse) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.setUiCapture(keyboard, mouse);
}
std::expected<platform::InputState, core::Error> RuntimeSession::sampleCameraInput() {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.sampleCameraInput();
}
std::expected<platform::InputState, core::Error> RuntimeSession::sampleWindowInput() {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.sampleWindowInput();
}
std::expected<void, core::Error> RuntimeSession::setCursorMode(platform::CursorMode mode) {
    if (m_impl->closed) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "this runtime session has no active window"));
    }
    return m_impl->frames.setCursorMode(mode);
}
std::optional<platform::CursorMode> RuntimeSession::cursorMode() const noexcept {
    return m_impl->closed ? std::nullopt : m_impl->frames.cursorMode();
}

std::expected<void, core::Error>
RuntimeSession::setDirectionalLight(const render::DirectionalLight& light) {
    return setDirectionalLightOverride(light);
}

std::expected<void, core::Error>
RuntimeSession::setDirectionalLightOverride(const std::optional<render::DirectionalLight>& light) {
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->scenes.hasSession() ||
        !m_impl->config.query.deferredLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting session is not active"));
    }
    const bool shadowPipelineEnabled = m_impl->backendShadowsEnabled();
    if (light.has_value()) {
        if (auto valid = render::validateDirectionalLight(*light); !valid) {
            return valid;
        }
        if (!shadowPipelineEnabled && light->castShadows) {
            return std::unexpected(makeError(
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "directional shadows require the shadow pipeline to be enabled at startup"));
        }
    }
    auto effective = render::resolveDirectionalLight(light, shadowPipelineEnabled);
    if (!effective) {
        return std::unexpected(std::move(effective.error()));
    }
    const render::SceneWorldBounds bounds =
        m_impl->scenes.published().bounds.value_or(render::SceneWorldBounds{});
    auto state = m_impl->buildLightingState(*effective, bounds);
    if (!state) {
        return std::unexpected(std::move(state.error()));
    }
    if (!m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render backend"));
    }

    detail::PreparedLighting candidate{};
    candidate.expectedGeneration = m_impl->scenes.generation();
    candidate.expectedContentRevision = m_impl->scenes.contentRevision();
    if (light.has_value()) {
        candidate.source = scene::DirectionalLight{
            effective->directionWorld,
            effective->color,
            effective->intensity,
            effective->castShadows};
    }
    candidate.effective = *effective;
    candidate.state = *state;

    const detail::LightingIntent intent = m_impl->scenes.hasActiveScene()
                                              ? detail::LightingIntent::EditScene
                                              : detail::LightingIntent::Preview;
    auto published = m_impl->scenes.publishLighting(candidate, intent);
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }

    if (!effective->castShadows &&
        m_impl->frames.settings().debugView == render::DebugViewMode::ShadowDepth) {
        m_impl->frames.acceptDebugView(render::DebugViewMode::Final);
    }
    if (m_impl->diagnostics) {
        const char* message =
            intent == detail::LightingIntent::Preview
                ? (state->shadowEnabled
                       ? "directional lighting preview updated (shadows=on, no active scene)"
                       : "directional lighting preview updated (shadows=off, no active scene)")
                : (light.has_value()
                       ? (state->shadowEnabled ? "directional lighting updated (shadows=on)"
                                               : "directional lighting updated (shadows=off)")
                       : (state->shadowEnabled
                              ? "directional lighting reset to scene default (shadows=on)"
                              : "directional lighting reset to scene default (shadows=off)"));
        static_cast<void>(m_impl->diagnostics->emit(
            {core::LogLevel::Info, "rhi", "rhi.lighting.directional", message, std::nullopt}));
    }
    return {};
}

std::optional<render::DirectionalLight> RuntimeSession::activeDirectionalLight() const noexcept {
    if (m_impl->closed || !m_impl->scenes.published().light) {
        return std::nullopt;
    }
    const auto& eff = *m_impl->scenes.published().light;
    return render::DirectionalLight{eff.directionWorld, eff.color, eff.intensity, eff.castShadows};
}

std::optional<render::DirectionalLight>
RuntimeSession::sceneDirectionalLightOverride() const noexcept {
    if (m_impl->closed) {
        return std::nullopt;
    }
    return m_impl->scenes.sceneDirectionalLightOverride();
}

bool RuntimeSession::shadowsAvailable() const noexcept {
    return !m_impl->closed && m_impl->backendShadowsEnabled() && m_impl->scenes.published().light &&
           m_impl->scenes.published().light->castShadows &&
           m_impl->frames.settings().shadow.mode != render::DirectionalShadowMode::Off;
}

std::expected<void, core::Error>
RuntimeSession::setShadowSettings(const render::DirectionalShadowSettings& settings) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "directional shadows require deferred lighting"));
    }
    if (!settings.valid()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid directional shadow settings"));
    }
    if (settings.mode != render::DirectionalShadowMode::Off && !m_impl->backendShadowsEnabled()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "directional shadows were disabled at session startup"));
    }
    m_impl->frames.acceptShadowSettings(settings, m_impl->scenes.published().camera);
    if (settings.mode == render::DirectionalShadowMode::Off &&
        m_impl->frames.settings().debugView == render::DebugViewMode::ShadowDepth) {
        m_impl->frames.acceptDebugView(render::DebugViewMode::Final);
    }
    return {};
}

render::DirectionalShadowSettings RuntimeSession::activeShadowSettings() const noexcept {
    return m_impl->frames.settings().shadow;
}

std::expected<void, core::Error>
RuntimeSession::setHzbSettings(const render::HzbSettings& settings) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "HZB occlusion culling requires deferred lighting"));
    }
    if (!settings.valid()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid HZB occlusion settings"));
    }
    if (settings.usesHzbCulling()) {
        const bool gpuIndirectActive =
            m_impl->config.query.staticIndirect.has_value() &&
            m_impl->config.query.staticIndirect->cullMode == render::StaticCullMode::GpuCompute;
        if (!gpuIndirectActive) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "HZB GPU occlusion culling requires GPU indirect culling mode"));
        }
    }
    if (settings.needsHzbPyramid()) {
        const render::HzbSupport support = m_impl->modern->hzbSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty() ? std::string("HZB depth pyramid is unsupported on device")
                                       : support.reason));
        }
    }
    m_impl->frames.acceptHzbSettings(settings);
    return {};
}

render::HzbSettings RuntimeSession::activeHzbSettings() const noexcept {
    return m_impl->frames.settings().hzb;
}

render::HzbSupport RuntimeSession::hzbSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::HzbSupport{false, "no active render session"};
    }
    return m_impl->modern->hzbSupport();
}

std::expected<void, core::Error> RuntimeSession::setExposureEV(float exposureEV) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting is not active"));
    }
    if (!std::isfinite(exposureEV)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "exposureEV must be finite"));
    }
    m_impl->frames.acceptExposure(exposureEV);
    return {};
}

float RuntimeSession::activeExposureEV() const noexcept {
    return m_impl->frames.settings().exposureEV;
}

std::expected<void, core::Error>
RuntimeSession::setPostProcess(const render::PostProcessSettings& settings) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "post-processing requires deferred lighting"));
    }
    if (!render::isValidPostProcessSettings(settings)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid post-processing settings"));
    }
    if (settings.gtao.depthMips &&
        settings.gtao.depthBackend == render::GtaoDepthBackend::Compute) {
        const render::GtaoDepthComputeSupport support = m_impl->modern->gtaoDepthComputeSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("GTAO Compute depth prefilter is unsupported on this device")
                    : support.reason));
        }
    }
    if (settings.gtao.evalBackend == render::GtaoEvalBackend::Compute ||
        settings.gtao.blurBackend != render::GtaoBlurBackend::Fragment) {
        const render::GtaoComputeSupport support = m_impl->modern->gtaoComputeSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("GTAO Compute passes are unsupported on this device")
                    : support.reason));
        }
    }
    if (settings.temporal.needsMotionVectors()) {
        const render::MotionVectorSupport support = m_impl->modern->motionVectorSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("GBuffer motion vectors are unsupported on this device")
                    : support.reason));
        }
    }
    if (settings.usesTaa()) {
        const render::TaaSupport support = m_impl->modern->taaSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty() ? std::string("Native TAA is unsupported on this device")
                                       : support.reason));
        }
    }
    if (settings.gtao.usesTemporalAccumulation()) {
        const render::GtaoComputeSupport support = m_impl->modern->gtaoTemporalSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty() ? std::string("Temporal GTAO is unsupported on this device")
                                       : support.reason));
        }
    }
    if (settings.sharpen.active()) {
        const render::SharpenSupport support = m_impl->modern->sharpenSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("Adaptive Sharpen is unsupported on this device")
                    : support.reason));
        }
    }
    m_impl->frames.acceptPostProcess(settings);
    return {};
}

render::PostProcessSettings RuntimeSession::activePostProcess() const noexcept {
    return m_impl->frames.settings().postProcess;
}

render::OitSupport RuntimeSession::oitSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::OitSupport{false, "no active render session"};
    }
    return m_impl->modern->oitSupport();
}

render::GtaoDepthComputeSupport RuntimeSession::gtaoDepthComputeSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::GtaoDepthComputeSupport{false, "no active render session"};
    }
    return m_impl->modern->gtaoDepthComputeSupport();
}

render::GtaoComputeSupport RuntimeSession::gtaoComputeSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::GtaoComputeSupport{false, "no active render session"};
    }
    return m_impl->modern->gtaoComputeSupport();
}

render::GtaoComputeSupport RuntimeSession::gtaoTemporalSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::GtaoComputeSupport{false, "no active render session"};
    }
    return m_impl->modern->gtaoTemporalSupport();
}

render::MotionVectorSupport RuntimeSession::motionVectorSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::MotionVectorSupport{false, 0u, "no active render session"};
    }
    return m_impl->modern->motionVectorSupport();
}

render::TaaSupport RuntimeSession::taaSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::TaaSupport{false, "no active render session"};
    }
    return m_impl->modern->taaSupport();
}

render::SharpenSupport RuntimeSession::sharpenSupport() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::SharpenSupport{false, "no active render session"};
    }
    return m_impl->modern->sharpenSupport();
}

std::expected<void, core::Error>
RuntimeSession::setTransparencyMode(render::TransparencyMode mode) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "transparency algorithm selection requires deferred lighting"));
    }
    if (!render::isValidTransparencyMode(mode)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "invalid transparency mode"));
    }
    if (mode == render::TransparencyMode::WeightedBlendedOIT) {
        const render::OitSupport support = m_impl->modern->oitSupport();
        if (!support.supported) {
            return std::unexpected(makeError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                support.reason.empty()
                    ? std::string("Weighted Blended OIT is unsupported on this device")
                    : support.reason));
        }
    }
    m_impl->frames.acceptTransparencyMode(mode);
    return {};
}

render::TransparencyMode RuntimeSession::activeTransparencyMode() const noexcept {
    return m_impl->frames.settings().transparencyMode;
}

std::expected<void, core::Error> RuntimeSession::setDebugView(render::DebugViewMode mode) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (mode == render::DebugViewMode::ShadowDepth && !shadowsAvailable()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "shadow depth view is unavailable while directional shadows are disabled"));
    }
    if (!m_impl->modern || !m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "deferred lighting is not active"));
    }
    if (static_cast<std::uint32_t>(mode) >= render::kDebugViewModeCount) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unsupported debug view mode"));
    }
    m_impl->frames.acceptDebugView(mode);
    return {};
}

render::DebugViewMode RuntimeSession::activeDebugView() const noexcept {
    return m_impl->frames.settings().debugView;
}

std::expected<void, core::Error>
RuntimeSession::applyObservationSettings(const ObservationSettings& settings) {
    if (auto valid = validateObservationSettings(settings); !valid) {
        return valid;
    }
    if (m_impl->closed || !m_impl->hasBackend() || !m_impl->scenes.hasSession() ||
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
    if (settings.viewMode == render::DebugViewMode::ShadowDepth &&
        !settings.directionalLight.castShadows) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "preset selects shadow_depth view while shadows are disabled"));
    }

    // Build and validate all derived GPU inputs upfront before mutating live session state.
    auto effective =
        render::resolveDirectionalLight(settings.directionalLight, shadowPipelineEnabled);
    if (!effective) {
        return std::unexpected(std::move(effective.error()));
    }
    const render::SceneWorldBounds bounds =
        m_impl->scenes.published().bounds.value_or(render::SceneWorldBounds{});
    auto lightingState = m_impl->buildLightingState(*effective, bounds);
    if (!lightingState) {
        return std::unexpected(std::move(lightingState.error()));
    }

    if (!m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render backend"));
    }
    if (auto valid = render::buildCameraData(settings.camera, {1u, 1u}); !valid) {
        return std::unexpected(valid.error());
    }
    if (!std::isfinite(settings.exposureEV)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "exposureEV must be finite"));
    }
    if (static_cast<std::uint32_t>(settings.viewMode) >= render::kDebugViewModeCount) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "unsupported debug view mode"));
    }

    detail::PreparedObservation candidate{};
    candidate.camera = settings.camera;
    candidate.lighting.expectedGeneration = m_impl->scenes.generation();
    candidate.lighting.expectedContentRevision = m_impl->scenes.contentRevision();
    candidate.lighting.source = scene::DirectionalLight{
        effective->directionWorld, effective->color, effective->intensity, effective->castShadows};
    candidate.lighting.effective = *effective;
    candidate.lighting.state = *lightingState;

    const detail::LightingIntent intent = m_impl->scenes.hasActiveScene()
                                              ? detail::LightingIntent::EditScene
                                              : detail::LightingIntent::Preview;
    auto published = m_impl->scenes.publishObservation(candidate, intent);
    if (!published) {
        return std::unexpected(std::move(published.error()));
    }
    m_impl->frames.acceptExposure(settings.exposureEV);
    m_impl->frames.acceptDebugView(settings.viewMode);
    m_impl->frames.requestCameraCut();
    return {};
}

std::expected<ObservationSettings, core::Error>
RuntimeSession::captureObservationSettings(std::string name, std::string sceneRef) const {
    if (m_impl->closed || !m_impl->scenes.published().camera) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active observation state to capture"));
    }
    ObservationSettings settings{};
    settings.version = kObservationSettingsVersion;
    settings.name = std::move(name);
    settings.sceneRef = std::move(sceneRef);
    settings.camera = *m_impl->scenes.published().camera;
    settings.exposureEV = m_impl->frames.settings().exposureEV;
    settings.directionalLight =
        activeDirectionalLight().value_or(render::defaultDirectionalLight());
    settings.viewMode = m_impl->frames.settings().debugView;
    if (auto valid = validateObservationSettings(settings); !valid) {
        return std::unexpected(std::move(valid.error()));
    }
    return settings;
}

std::expected<void, core::Error> RuntimeSession::setSceneOutputMode(render::SceneOutputMode mode) {
    if (m_impl->closed || !m_impl->hasBackend()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render backend"));
    }
    if (!m_impl->config.query.enableGBuffer && mode == render::SceneOutputMode::EditorViewport) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "editor offscreen viewport requires deferred lighting, GBuffer, static scene, and "
            "overlay rendering"));
    }
    m_impl->frames.acceptOutputMode(mode);
    return {};
}

render::SceneOutputMode RuntimeSession::sceneOutputMode() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::SceneOutputMode::Direct;
    }
    return m_impl->frames.settings().outputMode;
}

std::expected<render::ViewportSnapshot, core::Error>
RuntimeSession::configureViewport(render::ViewportRequest request) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern->configureViewport(request);
}

render::ViewportSnapshot RuntimeSession::viewportSnapshot() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::ViewportSnapshot{};
    }
    return m_impl->modern->viewportSnapshot();
}

std::expected<void, core::Error>
RuntimeSession::uploadOverlayFont(const render::OverlayFontAtlas& atlas) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern->uploadOverlayFont(atlas);
}

std::expected<render::OverlayTextureId, core::Error>
RuntimeSession::registerOverlayTexture(const render::OverlayTextureDesc& desc) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern->registerOverlayTexture(desc);
}

std::expected<void, core::Error>
RuntimeSession::unregisterOverlayTexture(render::OverlayTextureId id) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern->unregisterOverlayTexture(id);
}

rhi::PresentMode RuntimeSession::activePresentMode() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return rhi::PresentMode::Fifo;
    }
    return m_impl->modern->activePresentMode();
}

render::CpuFrameTimings RuntimeSession::lastCpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return render::CpuFrameTimings{};
    }
    return m_impl->modern->lastCpuTimings();
}

render::GpuFrameTimings RuntimeSession::latestGpuTimings() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        render::GpuFrameTimings unavailable{};
        unavailable.unavailableReason = "no active render session";
        return unavailable;
    }
    return m_impl->modern->latestGpuTimings();
}

render::FrameProfile RuntimeSession::latestFrameProfile() const {
    if (m_impl->closed || !m_impl->modern) {
        render::FrameProfile unavailable{};
        unavailable.unavailableReason = "no active render session";
        return unavailable;
    }
    return m_impl->modern->latestFrameProfile();
}

std::vector<render::GpuFrameTimings> RuntimeSession::takeCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->modern) {
        return {};
    }
    return m_impl->modern->takeCompletedGpuTimings();
}

std::expected<std::vector<render::GpuFrameTimings>, core::Error>
RuntimeSession::drainCompletedGpuTimings() {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    return m_impl->modern->drainCompletedGpuTimings();
}

std::uint32_t RuntimeSession::activeInstanceCount() const noexcept {
    return m_impl->closed ? 0u : m_impl->scenes.published().instanceCount;
}

render::WorldUploadStats RuntimeSession::lastWorldUpdateStats() const noexcept {
    return m_impl->modern ? m_impl->modern->lastWorldUpdateStats() : render::WorldUploadStats{};
}

render::ViewHistoryStats RuntimeSession::mainViewHistoryStats() const noexcept {
    return (m_impl->closed || !m_impl->modern) ? render::ViewHistoryStats{}
                                               : m_impl->modern->mainViewHistoryStats();
}

std::uint64_t RuntimeSession::staticSceneUploadCount() const noexcept {
    return m_impl->modern ? m_impl->modern->staticSceneUploadCount()
                          : m_impl->staticSceneUploadCount;
}

const SceneOutline& RuntimeSession::sceneOutline() const noexcept {
    static const SceneOutline kEmptyOutline{};
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return kEmptyOutline;
    }
    return m_impl->scenes.outline();
}

std::uint64_t RuntimeSession::sceneOutlineBuildCount() const noexcept {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return 0u;
    }
    return m_impl->scenes.outlineBuildCount();
}

std::uint64_t RuntimeSession::sceneContentRevision() const noexcept {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return 0u;
    }
    return m_impl->scenes.contentRevision();
}

bool RuntimeSession::hasActiveStaticScene() const noexcept {
    return !m_impl->closed && m_impl->scenes.hasActiveScene();
}

std::optional<SceneNodeDetails> RuntimeSession::findSceneNode(std::uint64_t id) const {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::nullopt;
    }
    return m_impl->scenes.findNode(id);
}

std::optional<MaterialSnapshot> RuntimeSession::findNodeMaterial(std::uint64_t id) const {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::nullopt;
    }
    return m_impl->scenes.findMaterial(id);
}

std::optional<std::uint64_t> RuntimeSession::pickNodeByRay(
    std::array<float, 3> rayOrigin, std::array<float, 3> rayDirection) const {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::nullopt;
    }
    return m_impl->scenes.pickNodeByRay(rayOrigin, rayDirection);
}

std::expected<MaterialSnapshot, core::Error>
RuntimeSession::updateNodeMaterial(const MaterialEditRequest& request) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.updateMaterial(
            request,
            [&](const render::StaticRenderInput& input, const render::StaticSceneDelta* delta) {
                return m_impl->prepareSceneInput(input, delta);
            });
    });
}

std::expected<SceneNodeDetails, core::Error>
RuntimeSession::updateNodeLight(const LightEditRequest& request) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.updateNodeLight(request, m_impl->scenePrepare());
    });
}

std::expected<void, core::Error>
RuntimeSession::setNodeVisibility(std::uint64_t id, bool visible, bool castShadows) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.editGeometry(
            detail::SetNodeVisibility{id, visible, castShadows}, m_impl->scenePrepare());
    });
}
std::expected<void, core::Error>
RuntimeSession::setNodeTransform(std::uint64_t id, const scene::Transform& transform) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.editGeometry(detail::SetNodeTransform{id, transform}, m_impl->scenePrepare());
    });
}
std::expected<SceneNodeDetails, core::Error>
RuntimeSession::updateNodeTransform(const TransformEditRequest& request) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.updateTransform(request, m_impl->scenePrepare());
    });
}
std::expected<std::optional<SceneNodeDetails>, core::Error> RuntimeSession::pollMeshSpawn(
    std::uint64_t& ticket,
    const std::filesystem::path& assetRef,
    std::string_view name,
    const scene::Transform& localTransform,
    SceneSubtreeSnapshot* undoSnapshot) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.pollMeshSpawn(
            ticket, assetRef, name, localTransform, m_impl->scenePrepare(), undoSnapshot);
    });
}
void RuntimeSession::cancelMeshSpawn(std::uint64_t ticket) {
    if (!m_impl->closed) {
        m_impl->scenes.cancelMeshSpawn(ticket);
    }
}

std::expected<SceneNodeDetails, core::Error> RuntimeSession::spawnMeshNode(
    const std::filesystem::path& assetRef,
    std::string name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    SceneSubtreeSnapshot* undoSnapshot) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.spawnMeshNode(
            assetRef,
            std::move(name),
            localTransform,
            parentId,
            m_impl->scenePrepare(),
            undoSnapshot);
    });
}
std::expected<SceneNodeDetails, core::Error> RuntimeSession::spawnLightNode(
    const scene::LocalLight& light,
    std::string_view name,
    const scene::Transform& localTransform,
    std::uint64_t parentId,
    SceneSubtreeSnapshot* undoSnapshot) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.spawnLightNode(
            light,
            std::string(name),
            localTransform,
            parentId,
            m_impl->scenePrepare(),
            undoSnapshot);
    });
}
std::expected<SceneNodeDetails, core::Error>
RuntimeSession::renameNode(std::uint64_t id, std::string_view name) {
    return m_impl->withSceneSession(
        [&](detail::SceneCoordinator& sc) { return sc.renameNode(id, std::string(name)); });
}
std::expected<SceneNodeDetails, core::Error>
RuntimeSession::duplicateNode(std::uint64_t id, SceneSubtreeSnapshot* undoSnapshot) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.duplicateNode(id, m_impl->scenePrepare(), undoSnapshot);
    });
}
std::expected<void, core::Error> RuntimeSession::removeNode(std::uint64_t id) {
    return m_impl->withSceneEdit(
        [&](detail::SceneCoordinator& sc) { return sc.removeNode(id, m_impl->scenePrepare()); });
}
std::optional<SceneSubtreeSnapshot>
RuntimeSession::captureSubtreeSnapshot(std::uint64_t rootId) const {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::nullopt;
    }
    return m_impl->scenes.captureSubtreeSnapshot(rootId);
}
std::expected<SceneNodeDetails, core::Error>
RuntimeSession::restoreSubtreeSnapshot(const SceneSubtreeSnapshot& snapshot) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.restoreSubtreeSnapshot(snapshot, m_impl->scenePrepare());
    });
}
std::expected<void, core::Error> RuntimeSession::setNodeParent(
    std::uint64_t id,
    std::uint64_t parent,
    scene::ReparentMode mode,
    std::optional<scene::Transform> localTransform) {
    return m_impl->withSceneEdit([&](detail::SceneCoordinator& sc) {
        return sc.editGeometry(
            detail::SetNodeParent{id, parent, mode, localTransform}, m_impl->scenePrepare());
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
RuntimeSession::replaceEnvironment(const render::EnvironmentUpload& upload, bool verifyRollback) {
    if (!m_impl->modern || m_impl->closed) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Capability,
                "no active render session",
                {}});
    }
    return m_impl->modern->replaceEnvironment(upload, verifyRollback);
}

std::expected<EnvironmentRequestId, core::Error>
RuntimeSession::requestEnvironment(const EnvironmentRequest& request) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "async environment pipeline is not enabled"));
    }
    return m_impl->assets.requestEnvironment(request);
}
bool RuntimeSession::pollEnvironmentUpdates() {
    if (m_impl->closed || !m_impl->modern) {
        return false;
    }
    return m_impl->assets.pollEnvironmentUpdates(
        [&](const render::EnvironmentUpload& upload,
            bool verify,
            std::optional<render::SkySettings>) -> std::expected<void, core::Error> {
            return m_impl->modern->replaceEnvironment(upload, verify);
        });
}

EnvironmentStatus RuntimeSession::environmentStatus() const noexcept {
    return m_impl->assets.status();
}

std::expected<void, core::Error>
RuntimeSession::setSkySettings(const render::SkySettings& settings) {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active render session"));
    }
    if (!m_impl->config.query.enableGBuffer) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "environment lighting is not enabled"));
    }
    if (!std::isfinite(settings.intensity) || settings.intensity < 0.F ||
        !std::isfinite(settings.rotationRadians)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "sky settings intensity must be non-negative finite and rotation must be finite"));
    }
    m_impl->assets.acceptSky(settings);
    return {};
}

render::SkySettings RuntimeSession::activeSkySettings() const noexcept {
    if (m_impl->closed || !m_impl->modern) {
        return {};
    }
    return m_impl->assets.sky();
}

std::expected<ShaderReloadSummary, core::Error> RuntimeSession::reloadChangedShaders() {
    if (m_impl->closed || !m_impl->modern) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "shader hot reload requires an active render session"));
    }
    return m_impl->modern->reloadChangedShaders();
}

std::expected<void, core::Error>
RuntimeSession::saveStaticScene(const std::filesystem::path& destination) const {
    if (m_impl->closed || !m_impl->scenes.hasSession()) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "no active static scene session"));
    }
    return m_impl->scenes.save(destination);
}

core::EndResult RuntimeSession::close() {
    if (m_impl->closed) {
        return m_impl->cachedClose;
    }

    // Strict ordered teardown: cancel & join background workers -> clear mailbox -> close GPU ->
    // close window -> finish diagnostics.
    m_impl->shutdownEnvironmentWorkers();

    const rhi::CloseResult closeResult = m_impl->closeBackend();
    m_impl->frames.closeWindow(closeResult.residualResources);

    const core::BuildInfo& build = core::buildInfo();
    core::RunSummaryInput summary;
    summary.runId = m_impl->config.diagnostics.runId;
    summary.identity = identityFor(build);
    summary.primaryError = m_impl->frames.error();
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
