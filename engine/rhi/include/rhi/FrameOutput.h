#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "rhi/PresentationSpec.h"
#include "rhi/Types.h"

namespace ar::rhi {

struct GBufferProbe {
    std::array<std::uint32_t, 2> pixel{};
    std::array<float, 4> baseColor{};
    std::array<float, 3> normal{};
    std::array<float, 2> material{};
    float depth = 0;
    std::array<float, 3> viewPosition{};
    std::optional<std::array<float, 3>> hdrColor;
    std::array<float, 3> emissive{0.F, 0.F, 0.F};
    float ambientOcclusion = 1.F;
};

struct FrameScreenshot {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
    // Diagnostic GBuffer samples decoded by render from rawProbes.
    std::vector<GBufferProbe> gbuffer{};
    std::optional<RawProbeCapture> rawProbes;
    struct IndirectVisibility {
        std::uint32_t visible;
        std::vector<std::uint64_t> drawnIds;
    };
    std::optional<IndirectVisibility> indirect;
};

enum class PresentStatus { Presented, Retry };

struct Win32Presentation {
    // Borrowed HWND. Keep the window alive through close, or until process exit if
    // close reports a retained Presentation.
    void* windowHandle = nullptr;
    std::vector<std::string> instanceExtensions;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    PresentMode presentMode = PresentMode::Fifo;
};

} // namespace ar::rhi
