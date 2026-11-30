#pragma once

#include <array>
#include <vector>
#include "platform/WindowInput.h"

namespace ar::platform::detail {
// Fixed storage keeps GLFW callbacks allocation-free.
class UiEventQueue {
public:
    static constexpr std::size_t capacity = 1024;
    static_assert(static_cast<std::size_t>(KeyCode::Count) + 4 < capacity);
    void push(const UiInputEvent& event) noexcept {
        if (event.kind == UiInputEvent::Kind::Focus) {
            m_focused = event.pressed;
        }
        if (m_size != 0 && event.kind == UiInputEvent::Kind::MouseMove &&
            m_events[m_size - 1].kind == UiInputEvent::Kind::MouseMove) {
            m_events[m_size - 1] = event;
            return;
        }
        if (m_size == capacity) {
            // Recover held state explicitly. A focus-loss/gain pair in one frame is not
            // sufficient: consumers may collapse it to a single final focus value.
            m_size = 0;
            for (std::uint16_t key = 1; key < static_cast<std::uint16_t>(KeyCode::Count); ++key) {
                m_events[m_size++] = UiInputEvent{
                    .kind = UiInputEvent::Kind::Key,
                    .key = static_cast<KeyCode>(key),
                    .pressed = false};
            }
            for (auto button : {MouseButton::Left, MouseButton::Right, MouseButton::Middle}) {
                m_events[m_size++] = UiInputEvent{
                    .kind = UiInputEvent::Kind::MouseButton,
                    .mouseButton = button,
                    .pressed = false};
            }
            m_events[m_size++] =
                UiInputEvent{.kind = UiInputEvent::Kind::Focus, .pressed = m_focused};
        }
        m_events[m_size++] = event;
    }
    std::vector<UiInputEvent> take() {
        std::vector<UiInputEvent> result(m_events.begin(), m_events.begin() + m_size);
        m_size = 0;
        return result;
    }

private:
    std::array<UiInputEvent, capacity> m_events{};
    std::size_t m_size = 0;
    bool m_focused = true;
};
} // namespace ar::platform::detail
