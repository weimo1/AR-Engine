#pragma once

#include "platform/WindowInput.h"
#include "platform/Window.h"
#include <vector>

namespace ar::runtime {
enum class FrameStatus { Presented, Paused, Closed };

struct FrameInputSnapshot {
    platform::FramebufferSize windowSize{};
    platform::FramebufferSize framebufferSize{};
    std::vector<platform::UiInputEvent> uiEvents;
    bool focused = true;
    bool visible = true;
    bool minimized = false;
    bool closeRequested = false;
};

struct ShaderReloadSummary {
    std::size_t checkedCount = 0u;
    std::size_t reloadedCount = 0u;
    std::size_t rebuiltPipelines = 0u;
    std::vector<std::string> reloadedIds;
    std::vector<std::string> errors;
};

} // namespace ar::runtime
