#pragma once

#include "assets/EnvironmentAsset.h"
#include "assets/MeshAsset.h"

namespace ar::assets {
// Fixed configuration; each call has local decoder state, so independent jobs may share a const
// importer. Results are owned immutable CPU data; no cache, version publication or GPU work.
class AssetImporter {
public:
    static std::expected<AssetImporter, AssetError>
    create(std::filesystem::path root, StaticMaterialMode mode = StaticMaterialMode::Opaque);
    std::expected<std::shared_ptr<const MeshAssetBundle>, AssetError>
    loadMesh(const std::filesystem::path& reference) const;
    std::expected<std::shared_ptr<const EnvironmentAsset>, AssetError> loadEnvironment(
        const std::filesystem::path& reference, const HdrDecodeLimits& limits = {}) const;
    [[nodiscard]] const std::filesystem::path& root() const noexcept {
        return m_root;
    }

private:
    AssetImporter(std::filesystem::path root, StaticMaterialMode mode);
    std::filesystem::path m_root;
    StaticMaterialMode m_mode;
};
} // namespace ar::assets
