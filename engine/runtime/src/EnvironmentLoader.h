#pragma once

#include <expected>
#include <memory>
#include <optional>
#include "assets/AssetStore.h"
#include "render/lighting/EnvironmentLighting.h"
#include "runtime/EnvironmentTypes.h"

namespace ar::core {
class JobSystem;
}
namespace ar::runtime::detail {
struct PreparedEnvironment {
    EnvironmentRequestId requestId = 0;
    std::uint64_t sceneGeneration = 0;
    std::string sourceLabel;
    std::uint32_t sourceWidth = 0, sourceHeight = 0;
    bool downscaled = false;
    double decodeMs = 0, bakeMs = 0;
    std::optional<render::SkySettings> applySkySettings;
    bool verifyUploadRollback = false;
    std::shared_ptr<const assets::EnvironmentAssetVersion> sourceVersion;
    std::optional<render::PackedBakedEnvironment> packed;
    std::string errorStage, errorMessage;
};
// Owner-thread coordinator. Borrowed JobSystem must outlive close/destruction.
// Workers capture owned immutable inputs only; GPU publication stays in RuntimeSession.
class EnvironmentLoader {
public:
    EnvironmentLoader(core::JobSystem& jobs, std::optional<std::filesystem::path> assetRoot);
    ~EnvironmentLoader();
    EnvironmentLoader(const EnvironmentLoader&) = delete;
    EnvironmentLoader& operator=(const EnvironmentLoader&) = delete;
    std::expected<void, core::Error> begin(
        EnvironmentRequestId id,
        std::uint64_t sceneGeneration,
        const EnvironmentRequest& request,
        const std::filesystem::path& resolvedHdr,
        std::string label);
    std::optional<PreparedEnvironment> takeReady();
    void cancel();

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::runtime::detail
