#pragma once

#include <cstddef>
#include <cstdint>

namespace ar::render {

enum class EnvironmentPreset { Constant, Directional };

inline constexpr std::uint32_t kEnvironmentBakeAlgorithmVersion = 1u;

struct EnvironmentBakeSettings {
    std::uint32_t skyboxExtent = 128u;
    std::uint32_t diffuseExtent = 32u;
    std::uint32_t specularExtent = 64u;
    std::uint32_t specularMipCount = 5u;
    std::uint32_t diffuseSamples = 128u;
    std::uint32_t specularSamples = 128u;
    std::uint32_t brdfExtent = 32u;
    std::size_t maxBakeBytes = 64u * 1024u * 1024u;
};

} // namespace ar::render
