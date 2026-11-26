#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>

#include "assets/StaticAssetCache.h"

namespace ar::assets::detail {

// Deterministically generates per-vertex orthogonal unit tangents (with bitangent handedness in w)
// for meshes that require normal mapping but do not supply a glTF TANGENT attribute.
// Splits vertices across UV/normal/handedness/crease seams, reconstructs indices, and rejects
// degenerate UVs or meshes exceeding maxElements.
[[nodiscard]] std::expected<void, AssetError> generateMeshTangents(
    StaticMesh& mesh, const std::filesystem::path& source, std::size_t maxElements);

} // namespace ar::assets::detail
