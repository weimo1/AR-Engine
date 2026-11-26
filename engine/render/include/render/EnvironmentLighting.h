#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>
#include <vector>

#include "core/Error.h"
#include "core/JobSystem.h"
#include "rhi/EnvironmentUpload.h"

namespace ar::assets {
struct DecodedEnvironment;
}

namespace ar::render {

enum class EnvironmentPreset { Constant, Directional };

inline constexpr std::uint32_t kEnvironmentBakeAlgorithmVersion = 1u;

struct EnvironmentCubeMip {
    std::uint32_t extent;
    // Face-major, then rows and columns. Faces follow Vulkan +X, -X, +Y, -Y, +Z, -Z.
    std::vector<std::array<float, 4>> texels;
};

struct EnvironmentLightingData {
    static constexpr std::uint32_t brdfExtent = 32;
    EnvironmentCubeMip diffuse;
    std::array<EnvironmentCubeMip, 5> specular;
    std::vector<std::array<float, 2>> brdf;
};

EnvironmentLightingData bakeEnvironmentLighting(EnvironmentPreset preset);

struct PackedEnvironmentLighting {
    std::vector<std::uint16_t> diffuse;
    std::vector<std::uint16_t> specular;
    std::vector<std::uint16_t> brdf;
};

PackedEnvironmentLighting packEnvironmentLighting(const EnvironmentLightingData& environment);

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

struct BakedEnvironment {
    std::string sourceIdentity;
    std::string bakeIdentity;
    std::uint32_t skyboxExtent = 0u;
    std::uint32_t diffuseExtent = 0u;
    std::uint32_t specularExtent = 0u;
    std::uint32_t specularMipCount = 0u;
    std::uint32_t brdfExtent = 0u;
    EnvironmentCubeMip skybox;
    EnvironmentCubeMip diffuse;
    std::vector<EnvironmentCubeMip> specular;
    std::vector<std::array<float, 2>> brdf;
};

struct PackedBakedEnvironment {
    std::string bakeIdentity;
    std::uint32_t skyboxExtent = 0u;
    std::uint32_t diffuseExtent = 0u;
    std::uint32_t specularExtent = 0u;
    std::uint32_t specularMipCount = 0u;
    std::uint32_t brdfExtent = 0u;
    std::vector<std::uint16_t> skybox;
    std::vector<std::uint16_t> diffuse;
    std::vector<std::uint16_t> specular;
    std::vector<std::uint16_t> brdf;

    [[nodiscard]] rhi::EnvironmentUpload uploadView() const noexcept {
        return rhi::EnvironmentUpload{
            diffuse,
            specular,
            brdf,
            skybox,
            diffuseExtent,
            specularExtent,
            specularMipCount,
            brdfExtent,
            skyboxExtent};
    }
};

// Pure deterministic CPU IBL & skybox cubemap baker from a decoded equirectangular HDR image.
// Checks cancel between face rows and returns an explicit error on cancellation or budget overflow.
[[nodiscard]] std::expected<BakedEnvironment, core::Error> bakeEnvironment(
    const assets::DecodedEnvironment& decoded,
    const EnvironmentBakeSettings& settings = {},
    const core::CancelToken& cancel = {});

// Pure deterministic CPU IBL & skybox cubemap baker for built-in procedural presets.
[[nodiscard]] std::expected<BakedEnvironment, core::Error> bakePresetEnvironment(
    EnvironmentPreset preset,
    const EnvironmentBakeSettings& settings = {},
    const core::CancelToken& cancel = {});

[[nodiscard]] PackedBakedEnvironment packBakedEnvironment(const BakedEnvironment& baked);

} // namespace ar::render
