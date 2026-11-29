#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "core/Uuid.h"

namespace ar::rhi {

// Dynamic per-pass GPU timestamp entry (zero hardcoded pass names).
struct GpuPassTiming {
    core::NameId passName{};
    std::string debugName;
    double durationMs = 0.0;
};

// Harvested per-frame GPU timestamp report for an arbitrary sequence of timed passes.
// Unavailable frames carry an explicit reason and never spoof zero durations.
struct GpuTimingFrame {
    std::uint64_t submittedFrame = 0u;
    bool available = false;
    std::string unavailableReason;
    double totalGpuMs = 0.0;
    std::vector<GpuPassTiming> passes;
};

} // namespace ar::rhi
