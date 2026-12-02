#pragma once
#include "assets/StaticAssetCache.h"
namespace ar::assets::detail {
// Internal precondition: path was resolved under the canonical root by resolveAssetPath.
std::expected<StaticMesh, AssetError> decodeResolvedMesh(
    const std::filesystem::path& root, const std::filesystem::path& path, StaticMaterialMode mode);
} // namespace ar::assets::detail
