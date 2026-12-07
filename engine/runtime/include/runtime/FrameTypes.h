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

} // namespace ar::runtime
