#pragma once

#include <cstdint>

namespace ar::render {

// Named Bindless sampler slots shared across passes to avoid duplicate registration/rollback.
struct SharedSamplerSlots {
    std::uint32_t pointRepeat = 0u;
    std::uint32_t linearClamp = 0u;
    std::uint32_t linearMipClamp = 0u;
    std::uint32_t shadowComparison = 0u;
    std::uint64_t bindingEpoch = 0u;
    std::uint32_t materialRepeat = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return pointRepeat != 0u && linearClamp != 0u && linearMipClamp != 0u &&
               shadowComparison != 0u && materialRepeat != 0u;
    }
};

} // namespace ar::render
