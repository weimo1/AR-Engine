#pragma once

#include <string>

#include "passes/common/PassInputContracts.h"
#include "render/graph/RenderGraph.h"

namespace ar::render {

// Validate before allocating graph resources. Disabled effects need no source or pipeline.
// An unbound epoch is legal for effects that use only texelFetch.
template <typename Settings>
[[nodiscard]] std::expected<void, core::Error> checkFullscreenEffect(
    const RenderGraph& graph,
    std::string_view name,
    bool prepared,
    std::uint64_t preparedEpoch,
    std::uint64_t frameEpoch,
    const Settings& settings) {
    if (preparedEpoch && preparedEpoch != frameEpoch) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::string(name) + " received stale shared samplers"});
    }
    if (!settings.valid()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                std::string(name) + " received invalid settings"});
    }
    if (!settings.active()) {
        return {};
    }
    if (!prepared) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidState,
                core::ErrorStage::Validation,
                std::string(name) + " requires prepare before addToGraph"});
    }
    if (graph.hasSetupError()) {
        return std::unexpected(*graph.setupError());
    }
    return {};
}

} // namespace ar::render
