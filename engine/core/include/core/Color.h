#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "core/Math.h"

namespace ar::core {

// Strong types separating linear Rec.709/sRGB scene radiance from sRGB-encoded UI/display color.
struct LinearColor {
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    float a = 1.0F;

    constexpr bool operator==(const LinearColor&) const noexcept = default;
};

struct SrgbColor {
    float r = 0.0F;
    float g = 0.0F;
    float b = 0.0F;
    float a = 1.0F;

    constexpr bool operator==(const SrgbColor&) const noexcept = default;
};

struct Rgba8 {
    std::uint8_t r = 0u;
    std::uint8_t g = 0u;
    std::uint8_t b = 0u;
    std::uint8_t a = 255u;

    constexpr bool operator==(const Rgba8&) const noexcept = default;
};

[[nodiscard]] inline float linearChannelToSrgb(float linear) noexcept {
    const float clamped = saturate(linear);
    if (clamped <= 0.0031308F) {
        return clamped * 12.92F;
    }
    return 1.055F * std::pow(clamped, 1.0F / 2.4F) - 0.055F;
}

[[nodiscard]] inline float srgbChannelToLinear(float srgb) noexcept {
    const float clamped = saturate(srgb);
    if (clamped <= 0.04045F) {
        return clamped / 12.92F;
    }
    return std::pow((clamped + 0.055F) / 1.055F, 2.4F);
}

[[nodiscard]] inline SrgbColor linearToSrgb(const LinearColor& color) noexcept {
    return SrgbColor{
        linearChannelToSrgb(color.r),
        linearChannelToSrgb(color.g),
        linearChannelToSrgb(color.b),
        saturate(color.a)};
}

[[nodiscard]] inline LinearColor srgbToLinear(const SrgbColor& color) noexcept {
    return LinearColor{
        srgbChannelToLinear(color.r),
        srgbChannelToLinear(color.g),
        srgbChannelToLinear(color.b),
        saturate(color.a)};
}

[[nodiscard]] inline Rgba8 toRgba8(const SrgbColor& color) noexcept {
    auto quantize = [](float v) noexcept -> std::uint8_t {
        return static_cast<std::uint8_t>(std::lround(saturate(v) * 255.0F));
    };
    return Rgba8{quantize(color.r), quantize(color.g), quantize(color.b), quantize(color.a)};
}

[[nodiscard]] inline SrgbColor fromRgba8(const Rgba8& color) noexcept {
    constexpr float kInv255 = 1.0F / 255.0F;
    return SrgbColor{
        static_cast<float>(color.r) * kInv255,
        static_cast<float>(color.g) * kInv255,
        static_cast<float>(color.b) * kInv255,
        static_cast<float>(color.a) * kInv255};
}

} // namespace ar::core
