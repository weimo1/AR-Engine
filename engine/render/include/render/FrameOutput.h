#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace ar::render {

struct RawProbeCapture {
    std::uint32_t sampleStrideBytes = 0;
    std::array<std::uint32_t, 6> attachmentByteOffsets{};
    std::vector<std::array<std::uint32_t, 2>> pixels;
    std::vector<std::byte> bytes;
    bool includesHdr = false;
    std::uint32_t extentWidth = 0u;
    std::uint32_t extentHeight = 0u;
};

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

} // namespace ar::render
