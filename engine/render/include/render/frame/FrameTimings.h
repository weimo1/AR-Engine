#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>

namespace ar::render {

// Per-frame CPU timings recorded around one submitted presentation frame.
struct CpuFrameTimings {
    std::uint64_t frameNumber = 0u;
    std::optional<double> cullMs;
    double recordSubmitMs = 0.0;
    double totalCpuMs = 0.0;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::optional<double> transparentCullMs;
    // Populated only when CPU far-to-near sorting ran (SortedAlpha); nullopt in OIT mode.
    std::optional<double> transparentSortMs;
    std::uint32_t transparentInstanceCount = 0u;
    std::uint32_t transparentDrawCount = 0u;
};

// Public status flag bits mirrored from shaders/shared/SdsmGpu.h (static_assert verified in
// FrameTelemetry.cpp) so editor/runtime consumers never need to include shader ABI headers.
namespace sdsm_status {
inline constexpr std::uint32_t kFallbackToFixed = 1u << 0u;
inline constexpr std::uint32_t kUsedTransparentBounds = 1u << 1u;
inline constexpr std::uint32_t kFrozen = 1u << 2u;
inline constexpr std::uint32_t kExpanded = 1u << 3u;
inline constexpr std::uint32_t kShrunk = 1u << 4u;
inline constexpr std::uint32_t kHeldByHysteresis = 1u << 5u;
} // namespace sdsm_status

// Completed async readback telemetry for T145 AdaptiveRange CSM (never blocks rendering).
struct SdsmTelemetryStats {
    float rawNear = 0.0F;
    float rawFar = 0.0F;
    float effectiveNear = 0.0F;
    float effectiveFar = 0.0F;
    std::array<float, 4> splitFar{};
    std::array<float, 4> worldTexelSize{};
    std::array<float, 4> fixedSplitFar{};
    std::array<float, 4> fixedWorldTexelSize{};
    std::uint32_t validPixelCount = 0u;
    std::uint32_t statusFlags = 0u;
    std::uint32_t cascadeCount = 0u;
    std::uint32_t holdFramesRemaining = 0u;
};

// Completed per-frame GPU pass durations harvested from timestamp queries after the frame's
// submission fence signals. Unavailable metrics carry an explicit reason and never spoof zero.
struct GpuFrameTimings {
    std::uint64_t frameNumber = 0u;
    bool available = false;
    std::string unavailableReason;
    std::optional<double> sdsmDepthRangeMs;
    std::optional<double> sdsmCascadePrepareMs;
    std::optional<double> shadowMs;
    std::array<std::optional<double>, 4> shadowCascadeCullMs{};
    std::array<std::optional<double>, 4> shadowCascadeDrawMs{};
    std::optional<double> cullMs;
    std::optional<double> depthPrepassMs;
    std::optional<double> hzbBuildMs;
    std::optional<double> occlusionCullMs;
    std::optional<double> occlusionRetestMs;
    std::optional<double> geometryMs;
    std::optional<double> lightingMs;
    std::optional<double> skyboxMs;
    std::optional<double> displayMs;
    std::optional<double> overlayMs;
    std::optional<double> totalGpuMs;
    std::optional<std::uint32_t> visibleCount;
    std::optional<std::uint32_t> drawCount;
    bool overflowed = false;
    std::optional<double> transparentMs;
    std::optional<double> oitAccumMs;
    std::optional<double> oitCompositeMs;
    std::optional<double> gtaoDepthMs;
    std::optional<double> gtaoMainMs;
    std::optional<double> gtaoBlurMs;
    std::optional<double> gtaoTemporalMs;
    std::optional<double> gtaoTotalMs;
    std::optional<double> bloomMs;
    std::optional<double> taaMs;
    std::optional<double> sharpenMs;
    std::optional<double> fxaaMs;
    std::optional<std::uint32_t> totalInstances;
    std::optional<std::uint32_t> frustumVisible;
    std::optional<std::uint32_t> occlusionCulled;
    std::optional<std::uint32_t> conservativeVisible;
    std::optional<std::uint32_t> mainVisible;
    std::optional<std::uint32_t> retested;
    std::optional<std::uint32_t> recovered;
    std::optional<std::uint32_t> finalVisible;
    std::optional<std::uint64_t> triangleCount;
    std::uint64_t additionalHzbMemoryBytes = 0u;
    std::uint64_t additionalSdsmMemoryBytes = 0u;
    std::optional<SdsmTelemetryStats> sdsmStats;
    // Encoded OcclusionCullingMode of the submitted frame that produced this sample.
    std::optional<std::uint8_t> sampledOcclusionMode;
};

} // namespace ar::render
