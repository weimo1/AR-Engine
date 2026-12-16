#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "core/Uuid.h"

namespace ar::render {

// Owned snapshot of a single timed RenderGraph pass in a completed GPU frame.
// Preserves arbitrary pass names (including newly added effects) and repeated occurrences
// (e.g. multi-mip Bloom passes) without hardcoded allowlists.
struct PassSample {
    core::NameId name{};
    std::uint32_t viewId = 0u;
    std::uint32_t occurrence = 0u;
    std::string label;
    // Missing or non-finite timestamps remain std::nullopt and never spoof zero.
    std::optional<double> gpuMs{};
};

// Owned completed-frame profiling snapshot correlated strictly by submittedFrame.
struct FrameProfile {
    std::uint64_t submittedFrame = 0u;
    // Populated only when a matching presented frame exists; nullopt for unpresented frames.
    std::optional<std::uint64_t> presentedFrame{};
    std::vector<PassSample> passes;
    std::optional<double> gpuTotalMs{};
    std::optional<std::uint32_t> visibleCount{};
    std::optional<std::uint32_t> drawCount{};
    bool overflowed = false;
    bool available = false;
    std::string unavailableReason;
    // True drops from bounded metadata/slot eviction or late out-of-window samples.
    std::uint64_t droppedFrameCount = 0u;
    // Normal ring-buffer history overwrites when no batch collector drains completed queues.
    std::uint64_t historyOverwrites = 0u;
};

} // namespace ar::render
