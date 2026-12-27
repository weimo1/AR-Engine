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

// Completed per-frame GPU pass durations harvested from timestamp queries after the frame's
// submission fence signals. Unavailable metrics carry an explicit reason and never spoof zero.
struct GpuFrameTimings {
    std::uint64_t frameNumber = 0u;
    bool available = false;
    std::string unavailableReason;
    std::optional<double> shadowMs;
    std::array<std::optional<double>, 4> shadowCascadeCullMs{};
    std::array<std::optional<double>, 4> shadowCascadeDrawMs{};
    std::optional<double> cullMs;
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
};

} // namespace ar::render
