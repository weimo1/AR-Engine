#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

namespace ar::core {

// Monotonic steady clock (immune to OS wall-clock adjustments).
class MonotonicClock {
public:
    [[nodiscard]] static std::uint64_t nowNanoseconds() noexcept {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
    }

    [[nodiscard]] static double nowSeconds() noexcept {
        return static_cast<double>(nowNanoseconds()) * 1e-9;
    }
};

// Frame timer tracking monotonic raw/clamped/smoothed delta times and smoothed FPS.
class FrameTimer {
public:
    explicit FrameTimer(double maxDeltaSeconds = 0.1, double smoothAlpha = 0.2) noexcept
        : m_maxDeltaSeconds(maxDeltaSeconds > 0.0 ? maxDeltaSeconds : 0.1),
          m_smoothAlpha(std::clamp(smoothAlpha, 0.01, 1.0)),
          m_lastNs(MonotonicClock::nowNanoseconds()) {}

    void reset() noexcept {
        m_lastNs = MonotonicClock::nowNanoseconds();
        m_frameIndex = 0u;
        m_rawDt = 0.0;
        m_clampedDt = 0.0;
        m_smoothDt = 0.0;
        m_smoothFps = 0.0;
        m_elapsedSeconds = 0.0;
        m_fpsAccumTime = 0.0;
        m_fpsAccumFrames = 0u;
    }

    // Advances the timer using MonotonicClock.
    double tick() noexcept {
        const std::uint64_t nowNs = MonotonicClock::nowNanoseconds();
        const std::uint64_t deltaNs = nowNs >= m_lastNs ? (nowNs - m_lastNs) : 0u;
        m_lastNs = nowNs;
        return tickWithDelta(static_cast<double>(deltaNs) * 1e-9);
    }

    // Deterministic step helper for unit tests and replay harnesses.
    double tickWithDelta(double deltaSeconds) noexcept {
        m_rawDt = (std::isfinite(deltaSeconds) && deltaSeconds >= 0.0) ? deltaSeconds : 0.0;
        m_clampedDt = (std::min)(m_rawDt, m_maxDeltaSeconds);
        if (m_frameIndex == 0u) {
            m_smoothDt = m_clampedDt;
        } else {
            m_smoothDt = m_smoothDt * (1.0 - m_smoothAlpha) + m_clampedDt * m_smoothAlpha;
        }
        m_elapsedSeconds += m_clampedDt;
        ++m_frameIndex;

        m_fpsAccumTime += m_clampedDt;
        ++m_fpsAccumFrames;
        if (m_fpsAccumTime >= 0.5 && m_fpsAccumTime > 0.0) {
            m_smoothFps = static_cast<double>(m_fpsAccumFrames) / m_fpsAccumTime;
            m_fpsAccumTime = 0.0;
            m_fpsAccumFrames = 0u;
        } else if (m_smoothFps == 0.0 && m_smoothDt > 0.0) {
            m_smoothFps = 1.0 / m_smoothDt;
        }
        return m_clampedDt;
    }

    [[nodiscard]] std::uint64_t frameIndex() const noexcept {
        return m_frameIndex;
    }
    [[nodiscard]] double rawDt() const noexcept {
        return m_rawDt;
    }
    [[nodiscard]] double clampedDt() const noexcept {
        return m_clampedDt;
    }
    [[nodiscard]] double smoothDt() const noexcept {
        return m_smoothDt;
    }
    [[nodiscard]] double smoothFps() const noexcept {
        return m_smoothFps;
    }
    [[nodiscard]] double elapsedSeconds() const noexcept {
        return m_elapsedSeconds;
    }

private:
    double m_maxDeltaSeconds = 0.1;
    double m_smoothAlpha = 0.2;
    std::uint64_t m_lastNs = 0u;
    std::uint64_t m_frameIndex = 0u;
    double m_rawDt = 0.0;
    double m_clampedDt = 0.0;
    double m_smoothDt = 0.0;
    double m_smoothFps = 0.0;
    double m_elapsedSeconds = 0.0;
    double m_fpsAccumTime = 0.0;
    std::uint32_t m_fpsAccumFrames = 0u;
};

} // namespace ar::core
