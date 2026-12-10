#include "AssetCoordinator.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <utility>
#include "EnvironmentLoader.h"
#include "SceneCoordinator.h"
#include "core/Diagnostics.h"
#include "core/JobSystem.h"
#include "core/Profile.h"
namespace ar::runtime::detail {
namespace {
core::Error makeError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return {category, stage, std::move(message), std::nullopt};
}
std::string pathToUtf8(const std::filesystem::path& path) {
    const auto u8 = path.generic_u8string();
    return std::string(u8.begin(), u8.end());
}

bool hasHdrExtension(const std::filesystem::path& path) {
    auto ext = path.extension().u8string();
    for (auto& ch : ext) {
        if (ch >= u8'A' && ch <= u8'Z') {
            ch = static_cast<char8_t>(ch + (u8'a' - u8'A'));
        }
    }
    return ext == u8".hdr";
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
    if (root.empty() || candidate.empty()) {
        return false;
    }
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
AssetCoordinator::AssetCoordinator() = default;
AssetCoordinator::~AssetCoordinator() = default;
void AssetCoordinator::initialize(
    const RuntimeConfig& config, core::JobSystem* jobs, core::DiagnosticSession* diagnostics) {
    m_config = &config;
    m_jobs = jobs;
    m_diagnostics = diagnostics;
}
void AssetCoordinator::close(SceneCoordinator& scenes) noexcept {
    if (m_closed) {
        return;
    }
    m_closed = true;
    if (m_loader) {
        m_loader->cancel();
    }
    scenes.closeAssetRequests();
    m_loader.reset();
    m_activeSource.reset();
    m_jobs = nullptr;
}
void AssetCoordinator::scenePublished(std::uint64_t generation) {
    const auto previous = std::exchange(m_sceneGeneration, generation);
    if (previous != generation && m_status.state == EnvironmentLoadState::Loading) {
        if (m_loader) {
            m_loader->cancel();
        }
        m_status.state = EnvironmentLoadState::Cancelled;
        m_status.errorStage.clear();
        m_status.errorMessage.clear();
        if (m_diagnostics) {
            static_cast<void>(m_diagnostics->emit(
                {core::LogLevel::Info,
                 "runtime",
                 "runtime.environment.cancelled",
                 "cancelled in-flight environment load on scene switch",
                 std::nullopt}));
        }
    }
}
std::expected<EnvironmentRequestId, core::Error>
AssetCoordinator::requestEnvironment(const EnvironmentRequest& request) {
    if (m_closed || !m_config || !m_jobs || !m_config->query.deferredLighting ||
        !m_config->query.deferredLighting->environmentLighting) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Capability,
            "async environment pipeline is not enabled"));
    }
    // RHI validates test-hook gating on verifyUploadRollback when replaceEnvironment executes.
    const auto reportRejection = [&](const char* stage, const std::string& message) {
        if (m_diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.rejected";
            evt.message = std::string("stage=") + stage + " " + message;
            static_cast<void>(m_diagnostics->emit(evt));
        }
    };
    // A rejected call has no request identity. It must not overwrite the accepted request's
    // state (in particular Loading, which scene-switch cancellation relies upon).
    const auto failImmediate = [&](const char* stage, const std::string& message) {
        reportRejection(stage, message);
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
        if (sky.renderSkybox && m_config->query.deferredLighting->skyboxFragment.empty() &&
            m_config->shaderDirectory.empty()) {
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
            if (m_config->staticAssetRoot) {
                if (m_config->staticAssetRoot->empty()) {
                    return failImmediate("decode", "configured asset root is empty");
                }
                std::error_code ec;
                const auto rootCanon =
                    std::filesystem::weakly_canonical(*m_config->staticAssetRoot, ec);
                if (ec || rootCanon.empty()) {
                    return failImmediate("decode", "cannot resolve configured asset root");
                }
                const auto candCanon = std::filesystem::weakly_canonical(
                    *m_config->staticAssetRoot / request.hdrPath, ec);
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

    if (!m_loader) {
        m_loader = std::make_unique<detail::EnvironmentLoader>(*m_jobs, m_config->staticAssetRoot);
    }
    const auto reqId = m_latestRequest + 1u;
    auto submitted =
        m_loader->begin(reqId, m_sceneGeneration, request, resolvedHdrPath, std::move(label));
    if (!submitted) {
        reportRejection("schedule", submitted.error().message);
        return std::unexpected(submitted.error());
    }
    m_latestRequest = reqId;
    m_status.state = EnvironmentLoadState::Loading;
    m_status.latestRequestId = reqId;
    m_status.errorStage.clear();
    m_status.errorMessage.clear();
    return reqId;
}

bool AssetCoordinator::pollEnvironmentUpdates(const Publish& publish) {
    if (m_closed) {
        return false;
    }
    if (!m_loader) {
        return false;
    }
    auto item = m_loader->takeReady();
    if (!item || item->requestId != m_latestRequest || item->sceneGeneration != m_sceneGeneration) {
        return false;
    }
    if (!item->packed) {
        m_status.state = EnvironmentLoadState::Failed;
        m_status.lastDecodeMs = item->decodeMs;
        m_status.lastBakeMs = item->bakeMs;
        m_status.errorStage = item->errorStage;
        m_status.errorMessage = item->errorMessage;
        if (m_diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.failed";
            evt.message = "stage=" + item->errorStage + " " + item->errorMessage;
            static_cast<void>(m_diagnostics->emit(evt));
        }
        return true;
    }

    AR_PROFILE_SCOPE_N("Environment.Publish");
    const auto publishStart = std::chrono::steady_clock::now();
    auto published =
        publish(item->packed->uploadView(), item->verifyUploadRollback, item->applySkySettings);
    const auto publishEnd = std::chrono::steady_clock::now();
    const double publishMs =
        std::chrono::duration<double, std::milli>(publishEnd - publishStart).count();

    if (!published) {
        m_status.state = EnvironmentLoadState::Failed;
        m_status.lastDecodeMs = item->decodeMs;
        m_status.lastBakeMs = item->bakeMs;
        m_status.lastPublishMs = publishMs;
        m_status.errorStage = "upload";
        m_status.errorMessage = published.error().message;
        if (m_diagnostics) {
            core::Event evt{};
            evt.level = core::LogLevel::Warning;
            evt.module = "runtime";
            evt.eventId = "runtime.environment.failed";
            evt.message = "stage=upload " + published.error().message;
            static_cast<void>(m_diagnostics->emit(evt));
        }
        return true;
    }

    if (item->applySkySettings) {
        m_sky = *item->applySkySettings;
    }
    m_status.state = EnvironmentLoadState::Applied;
    m_activeSource = std::move(item->sourceVersion);
    m_status.activeAssetVersion = m_activeSource ? m_activeSource->number : 0;
    m_status.activeRequestId = item->requestId;
    m_status.sourceLabel = item->sourceLabel;
    m_status.activeIdentity = item->packed->bakeIdentity;
    m_status.sourceWidth = item->sourceWidth;
    m_status.sourceHeight = item->sourceHeight;
    m_status.downscaled = item->downscaled;
    m_status.lastDecodeMs = item->decodeMs;
    m_status.lastBakeMs = item->bakeMs;
    m_status.lastPublishMs = publishMs;
    m_status.errorStage.clear();
    m_status.errorMessage.clear();
    if (m_diagnostics) {
        core::Event evt{};
        evt.level = core::LogLevel::Info;
        evt.module = "runtime";
        evt.eventId = "runtime.environment.applied";
        evt.message = "source=" + item->sourceLabel +
                      " decode_ms=" + std::to_string(item->decodeMs) +
                      " bake_ms=" + std::to_string(item->bakeMs) +
                      " publish_ms=" + std::to_string(publishMs) +
                      (item->downscaled ? " downscaled=true" : " downscaled=false");
        static_cast<void>(m_diagnostics->emit(evt));
    }
    return true;
}

} // namespace ar::runtime::detail
