#pragma once

#include <compare>
#include <cstdint>
#include <filesystem>

namespace ar::assets {
enum class AssetKind : std::uint8_t { Mesh, Material, Texture, Environment };
// Logical identity within one fixed canonical asset root; not a globally unique filesystem ID.
struct AssetId {
    std::filesystem::path reference;
    AssetKind kind = AssetKind::Mesh;
    std::uint32_t subresource = 0;
    auto operator<=>(const AssetId&) const = default;
};
} // namespace ar::assets
