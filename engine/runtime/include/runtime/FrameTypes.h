#pragma once

#include "platform/WindowInput.h"
#include "platform/Window.h"
#include "render/frame/FrameOutput.h"
#include "render/presentation/OverlayTypes.h"
#include <vector>

namespace ar::runtime {
enum class FrameStatus { Presented, Paused, Closed };

using EventPollPolicy = platform::EventPollPolicy;

struct PresentFrameRequest {
    render::FrameScreenshot* screenshot = nullptr;
    const render::OverlayDrawList* overlay = nullptr;
    EventPollPolicy pollPolicy = EventPollPolicy::PollAtEntry;
};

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
