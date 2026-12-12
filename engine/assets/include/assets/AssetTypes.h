#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ar::assets {
struct StaticVertex {
    std::array<float, 3> position;
    std::array<float, 2> uv;
    bool operator==(const StaticVertex&) const = default;
};
enum class AssetStage { Resolve, Read, Parse, Geometry, Decode, Material };
enum class StaticMaterialMode { BaseColorOnly, Opaque };
enum class AlphaMode : std::uint8_t { Opaque = 0u, Mask = 1u, Blend = 2u };
struct AssetError {
    AssetStage stage;
    std::filesystem::path source;
    std::string message;
};
} // namespace ar::assets
