#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ar::rhi {

// Packed binary16 texels. Cube data is mip-major, then face-major, then row-major.
struct EnvironmentUpload {
    std::span<const std::uint16_t> diffuse;
    std::span<const std::uint16_t> specular;
    std::span<const std::uint16_t> brdf;
    // Optional dedicated skybox cubemap (mip 0, 6 faces, RGBA16F). Empty reuses specular mip 0.
    std::span<const std::uint16_t> skybox{};
    std::uint32_t diffuseExtent = 16u;
    std::uint32_t specularExtent = 16u;
    std::uint32_t specularMipCount = 5u;
    std::uint32_t brdfExtent = 32u;
    std::uint32_t skyboxExtent = 0u;
};

struct SkySettings {
    float intensity = 1.0F;
    float rotationRadians = 0.0F;
    bool renderSkybox = false;

    bool operator==(const SkySettings&) const = default;
};

} // namespace ar::rhi
