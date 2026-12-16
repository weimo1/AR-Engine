#pragma once
#include <functional>
#include "runtime/RuntimeConfig.h"
#include "runtime/EnvironmentTypes.h"
namespace ar::assets {
struct EnvironmentAssetVersion;
}
namespace ar::core {
class JobSystem;
class DiagnosticSession;
} // namespace ar::core
namespace ar::runtime::detail {
class EnvironmentLoader;
class SceneCoordinator;
// Owner-thread environment publication and shared asset shutdown. Workers never capture this
// object.
class AssetCoordinator {
public:
    using Publish = std::function<std::expected<void, core::Error>(
        const render::EnvironmentUpload&, bool, std::optional<render::SkySettings>)>;
    AssetCoordinator();
    ~AssetCoordinator();
    void initialize(
        const RuntimeConfig& config, core::JobSystem* jobs, core::DiagnosticSession* diagnostics);
    std::expected<EnvironmentRequestId, core::Error> requestEnvironment(const EnvironmentRequest&);
    bool pollEnvironmentUpdates(const Publish&);
    void scenePublished(std::uint64_t generation);
    void close(SceneCoordinator& scenes) noexcept;
    [[nodiscard]] const EnvironmentStatus& status() const noexcept {
        return m_status;
    }
    [[nodiscard]] render::SkySettings sky() const noexcept {
        return m_sky;
    }
    void acceptSky(const render::SkySettings& sky) noexcept {
        m_sky = sky;
    }

private:
    const RuntimeConfig* m_config =
        nullptr; // Immutable composition-root data, outlives coordinator.
    core::JobSystem* m_jobs = nullptr;
    core::DiagnosticSession* m_diagnostics = nullptr;
    std::unique_ptr<EnvironmentLoader> m_loader;
    EnvironmentRequestId m_latestRequest = 0;
    std::uint64_t m_sceneGeneration = 0;
    EnvironmentStatus m_status{};
    render::SkySettings m_sky{};
    std::shared_ptr<const assets::EnvironmentAssetVersion> m_activeSource;
    bool m_closed = false;
};
} // namespace ar::runtime::detail
