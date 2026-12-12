#pragma once

#include <array>
#include <optional>

#include "assets/AssetTypes.h"
#include "assets/TextureAsset.h"

namespace ar::assets {
// Pure factors and logical references: no decoded pixels or renderer handles.
struct MaterialAsset {
    AssetId id;
    std::array<float, 4> baseColorFactor{1.F, 1.F, 1.F, 1.F};
    float metallicFactor = 1.F;
    float roughnessFactor = 1.F;
    std::optional<MaterialTextureBinding> baseColor;
    std::optional<MaterialTextureBinding> metallicRoughness;
    std::optional<MaterialTextureBinding> normal;
    float normalScale = 1.F;
    std::optional<MaterialTextureBinding> emissive;
    std::array<float, 3> emissiveFactor{0.F, 0.F, 0.F};
    std::optional<MaterialTextureBinding> occlusion;
    float occlusionStrength = 1.F;
    bool doubleSided = false;
    std::array<float, 4> uvScaleOffset{1.F, 1.F, 0.F, 0.F};
    AlphaMode alphaMode = AlphaMode::Opaque;
    float alphaCutoff = 0.5F;
};
} // namespace ar::assets
