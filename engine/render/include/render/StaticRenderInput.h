#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace ar::assets {
struct StaticMesh;
}

namespace ar::render {

enum class AlphaMode : std::uint8_t { Opaque = 0u, Mask = 1u, Blend = 2u };

inline constexpr std::uint32_t kMaxLocalLights = 64u;

enum class LocalLightKind : std::uint8_t { Point = 0u, Spot = 1u };

// World-space punctual light (Point / Spot, glTF KHR_lights_punctual).
// intensity is candela (lm/sr); range is finite positive; Spot requires 0 <= inner < outer <= pi/2.
struct LocalLight {
    std::uint64_t objectId = 0u;
    LocalLightKind kind = LocalLightKind::Point;
    std::array<float, 3> worldPosition{0.F, 0.F, 0.F};
    std::array<float, 3> worldDirection{0.F, 0.F, -1.F};
    std::array<float, 3> color{1.F, 1.F, 1.F};
    float intensity = 10.F;
    float range = 10.F;
    float innerConeRadians = 0.261799388F;
    float outerConeRadians = 0.523598776F;
    bool enabled = true;

    bool operator==(const LocalLight&) const = default;
};

struct StaticCamera {
    std::array<float, 3> position{};
    std::array<float, 4> orientation{0.F, 0.F, 0.F, 1.F};
    float verticalFovRadians = 0.785398163F;
    float nearPlane = 0.1F;
    float farPlane = 100.F;

    bool operator==(const StaticCamera&) const = default;
};

struct MaterialOverride {
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    float metallicFactor = 1.F;
    float roughnessFactor = 1.F;
    std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};
    float normalScale = 1.F;
    float occlusionStrength = 1.F;
    bool doubleSided = false;
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5F;

    bool operator==(const MaterialOverride&) const = default;
};

struct StaticDraw {
    std::uint64_t objectId;
    std::array<float, 16> modelMatrix;
    std::shared_ptr<const assets::StaticMesh> mesh;
    bool castShadows = true;
    std::uint32_t materialId = 0u;
    std::optional<MaterialOverride> materialOverride{};
};

// Owning edit values. Resource identity/content changes use full scene replacement.
struct StaticSceneDelta {
    std::vector<StaticDraw> upserts;
    std::vector<std::uint64_t> removed;
    std::optional<std::vector<LocalLight>> localLights{};
};

struct DirectionalLight {
    std::array<float, 3> direction{-0.4F, -0.85F, -0.35F};
    std::array<float, 3> color{1.F, 1.F, 1.F};
    float intensity = 6.0F;
    bool castShadows = true;

    bool operator==(const DirectionalLight&) const = default;
};

struct StaticRenderInput {
    StaticCamera camera;
    std::vector<StaticDraw> draws;
    std::optional<DirectionalLight> directionalLight{};
    std::vector<LocalLight> localLights{};
};

} // namespace ar::render
