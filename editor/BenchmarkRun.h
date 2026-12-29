#pragma once

#include "runtime/PresentationTypes.h"
#include <cstdint>
#include <expected>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "AppPaths.h"
#include "render/View.h"
#include "render/lighting/EnvironmentSettings.h"
#include "render/scene/StaticRenderInput.h"

namespace ar::app {

inline constexpr std::uint32_t kBenchmarkSpecVersion = 1u;

enum class BenchmarkCameraPath : std::uint8_t {
    Sweep = 0,
    Static = 1,
    Strafe = 2,
    Advance = 3,
    CornerReveal = 4,
};

enum class BenchmarkCaptureMode : std::uint8_t {
    Final = 0,
    AoFiltered = 1,
    AoRaw = 2,
    AoTemporal = 3,
    AoHistoryWeight = 4,
    AoRejectReason = 5,
    SharpenDelta = 6,
    SharpenContrast = 7,
};

struct BenchmarkConfig {
    std::uint32_t version = kBenchmarkSpecVersion;
    std::string name;
    std::string presetVersion = "p6-bench-v1";
    std::uint64_t seed = 0u;
    std::filesystem::path scene;
    std::filesystem::path assetRoot;
    bool descriptorHeap = false;
    runtime::StaticCullMode cullMode = runtime::StaticCullMode::GpuCompute;
    runtime::PresentMode presentMode = runtime::PresentMode::Immediate;
    std::uint32_t width = 1280u;
    std::uint32_t height = 720u;
    bool shadows = true;
    std::uint32_t shadowResolution = 2048u;
    render::DirectionalShadowSettings shadowSettings{};
    float exposureEV = 0.F;
    render::EnvironmentPreset environment = render::EnvironmentPreset::Directional;
    render::PostProcessSettings postProcess{};
    render::HzbSettings hzbSettings{};
    std::optional<render::StaticCamera> cameraOverride{};
    BenchmarkCameraPath cameraPath = BenchmarkCameraPath::Sweep;
    std::optional<float> cameraPathAmplitude{};
    std::uint32_t warmupFrames = 16u;
    std::uint32_t sampleFrames = 120u;
    std::uint32_t repeats = 1u;
    std::uint32_t capacity = UINT32_MAX;
    bool hidden = true;
    std::vector<std::uint32_t> captureFrames{};
    std::vector<BenchmarkCaptureMode> captureModes{};
    std::filesystem::path outputDir;
};

struct BenchmarkMetricStats {
    std::size_t sampleCount = 0u;
    std::size_t missingCount = 0u;
    std::optional<double> minMs;
    std::optional<double> medianMs;
    std::optional<double> p95Ms;
    std::optional<double> maxMs;
    std::optional<double> meanMs;
};

struct BenchmarkCpuSample {
    std::uint32_t repeatIndex = 0u;
    std::uint32_t sampleIndex = 0u;
    runtime::CpuFrameTimings timings{};
};

struct BenchmarkFrameRecord {
    std::uint32_t repeatIndex = 0u;
    std::uint32_t sampleIndex = 0u;
    std::uint64_t frameNumber = 0u;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::optional<double> cpuCullMs;
    double cpuRecordSubmitMs = 0.0;
    double cpuTotalMs = 0.0;
    bool gpuAvailable = false;
    std::string gpuUnavailableReason;
    std::optional<double> gpuCullMs;
    std::optional<double> gpuDepthPrepassMs;
    std::optional<double> gpuHzbBuildMs;
    std::optional<double> gpuOcclusionCullMs;
    std::optional<double> gpuOcclusionRetestMs;
    std::optional<double> gpuSdsmDepthRangeMs;
    std::optional<double> gpuSdsmCascadePrepareMs;
    std::optional<double> gpuShadowMs;
    std::uint64_t additionalSdsmMemoryBytes = 0u;
    std::optional<render::SdsmTelemetryStats> sdsmStats;
    std::array<std::optional<double>, render::kMaxShadowCascades> gpuShadowCascadeCullMs{};
    std::array<std::optional<double>, render::kMaxShadowCascades> gpuShadowCascadeDrawMs{};
    std::optional<double> gpuGeometryMs;
    std::optional<double> gpuLightingMs;
    std::optional<double> gpuGtaoDepthMs;
    std::optional<double> gpuGtaoMainMs;
    std::optional<double> gpuGtaoBlurMs;
    std::optional<double> gpuGtaoTemporalMs;
    std::optional<double> gpuGtaoTotalMs;
    std::optional<double> gpuBloomMs;
    std::optional<double> gpuTaaMs;
    std::optional<double> gpuSharpenMs;
    std::optional<double> gpuFxaaMs;
    std::optional<double> gpuDisplayMs;
    std::optional<double> gpuTotalMs;
    std::optional<std::uint32_t> frustumVisible;
    std::optional<std::uint32_t> occlusionCulled;
    std::optional<std::uint32_t> mainVisible;
    std::optional<std::uint32_t> retested;
    std::optional<std::uint32_t> recovered;
    std::optional<std::uint32_t> finalVisible;
    std::optional<std::uint64_t> triangleCount;
};

struct BenchmarkSummaryMetadata {
    std::string status = "completed";
    std::string mode = "timing";
    std::string skipReason;
    std::string deviceName;
    std::string deviceApi;
    std::optional<std::uint32_t> driverVersion;
    bool validationEnabled = false;
    std::string buildConfiguration;
    std::string buildIdentity;
    std::uint32_t instanceCount = 0u;
    runtime::PresentMode activePresentMode = runtime::PresentMode::Fifo;
    std::vector<std::string> capturedFiles{};
    std::uint64_t colorHistoryVramBytes = 0u;
    std::uint64_t depthHistoryVramBytes = 0u;
    std::uint64_t aoHistoryVramBytes = 0u;
    std::uint64_t totalHistoryVramBytes = 0u;
    std::uint64_t shadowVramBytes = 0u;
    std::uint64_t hzbExtraVramBytes = 0u;
    std::uint64_t triangleCount = 0u;
};

[[nodiscard]] std::expected<BenchmarkConfig, std::string>
loadBenchmarkConfig(const std::filesystem::path& specPath, const AppPaths& paths);

[[nodiscard]] render::StaticCamera evaluateBenchmarkCamera(
    const render::StaticCamera& baseCamera,
    std::uint32_t frameIndex,
    std::uint32_t totalFrames) noexcept;

[[nodiscard]] render::StaticCamera evaluateBenchmarkCamera(
    const render::StaticCamera& baseCamera,
    std::uint32_t frameIndex,
    std::uint32_t totalFrames,
    BenchmarkCameraPath path,
    std::optional<float> amplitudeOverride = std::nullopt) noexcept;

[[nodiscard]] BenchmarkMetricStats
computeMetricStats(std::span<const double> validSamples, std::size_t missingCount = 0u);

[[nodiscard]] std::vector<BenchmarkFrameRecord> joinBenchmarkSamples(
    std::span<const BenchmarkCpuSample> cpuSamples,
    std::span<const runtime::GpuFrameTimings> gpuSamples,
    runtime::StaticCullMode cullMode);

[[nodiscard]] std::expected<void, std::string> writeBenchmarkOutputs(
    const BenchmarkConfig& config,
    const BenchmarkSummaryMetadata& metadata,
    std::span<const BenchmarkFrameRecord> records);

[[nodiscard]] int runBenchmark(const BenchmarkConfig& config, const AppPaths& paths);

} // namespace ar::app
