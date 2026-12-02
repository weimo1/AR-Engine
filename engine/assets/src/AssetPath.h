#pragma once

#include "assets/StaticAssetCache.h"

namespace ar::assets::detail {
// Uses the same containment rules as the synchronous loader. Root must be canonical.
std::expected<std::filesystem::path, AssetError>
resolveAssetPath(const std::filesystem::path& root, const std::filesystem::path& reference);
std::expected<std::filesystem::path, AssetError> resolveAssetPath(
    const std::filesystem::path& root,
    const std::filesystem::path& reference,
    const std::filesystem::path& extension);
} // namespace ar::assets::detail
