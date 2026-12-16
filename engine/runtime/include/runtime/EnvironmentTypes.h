#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "render/lighting/EnvironmentSettings.h"
#include "render/lighting/EnvironmentUpload.h"

namespace ar::runtime {

using EnvironmentRequestId = std::uint64_t;

enum class EnvironmentSourceKind { Preset, HdrFile };

enum class EnvironmentLoadState { Idle, Loading, Applied, Cancelled, Failed };

struct EnvironmentRequest {
    EnvironmentSourceKind kind = EnvironmentSourceKind::Preset;
    render::EnvironmentPreset preset = render::EnvironmentPreset::Directional;
    std::filesystem::path hdrPath;
    render::EnvironmentBakeSettings bakeSettings{};
    // Optional sky settings applied atomically when this environment publishes to the GPU.
    std::optional<render::SkySettings> applySkySettings{};
    // Test-hook-only rollback injection during GPU environment upload.
    bool verifyUploadRollback = false;
};

struct EnvironmentStatus {
    EnvironmentLoadState state = EnvironmentLoadState::Idle;
    EnvironmentRequestId activeRequestId = 0u;
    EnvironmentRequestId latestRequestId = 0u;
    // Revision within the HDR asset's root/path scope; zero for procedural presets.
    // Only changes after successful GPU publication. Revisions may skip unloaded versions.
    std::uint64_t activeAssetVersion = 0u;
    std::string sourceLabel;
    std::string activeIdentity;
    std::uint32_t sourceWidth = 0u;
    std::uint32_t sourceHeight = 0u;
    bool downscaled = false;
    double lastDecodeMs = 0.0;
    double lastBakeMs = 0.0;
    double lastPublishMs = 0.0;
    std::string errorStage;
    std::string errorMessage;

    bool operator==(const EnvironmentStatus&) const = default;
};

} // namespace ar::runtime
