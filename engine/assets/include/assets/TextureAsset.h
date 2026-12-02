#pragma once

#include <cstdint>
#include <vector>

#include "assets/AssetId.h"

namespace ar::assets {
// Encoded RGBA8 file bytes. Sampling color interpretation belongs to the material binding.
struct TextureAsset {
    AssetId id;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> rgba;
};
enum class TextureColorSpace : std::uint8_t { Linear, Srgb };
struct MaterialTextureBinding {
    AssetId texture;
    TextureColorSpace colorSpace = TextureColorSpace::Linear;
};
} // namespace ar::assets
