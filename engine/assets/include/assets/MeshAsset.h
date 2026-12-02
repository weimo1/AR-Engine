#pragma once

#include <array>
#include <memory>
#include <vector>

#include "assets/MaterialAsset.h"
#include "assets/AssetTypes.h"

namespace ar::assets {
struct MeshAsset {
    AssetId id;
    std::vector<StaticVertex> vertices;
    std::vector<std::uint32_t> indices;
    std::vector<std::array<float, 3>> normals;
    std::vector<std::array<float, 4>> tangents;
    std::array<float, 3> boundsMin{};
    std::array<float, 3> boundsMax{};
    AssetId defaultMaterial;
};
// One complete import transaction; its root scopes all logical IDs. Resolve material references
// against THIS bundle's textures, never a different version's latest texture table.
struct MeshAssetBundle {
    std::filesystem::path root;
    std::shared_ptr<const MeshAsset> mesh;
    std::shared_ptr<const MaterialAsset> material;
    std::vector<std::shared_ptr<const TextureAsset>> textures;
};
} // namespace ar::assets
