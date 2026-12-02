#pragma once
#include "assets/AssetImporter.h"

namespace ar::assets {
struct MeshAssetVersion {
    std::uint64_t number = 0;
    std::shared_ptr<const MeshAssetBundle> assets;
};
struct EnvironmentAssetVersion {
    std::uint64_t number = 0;
    std::shared_ptr<const EnvironmentAsset> asset;
};
// Owner-thread publication; importing is separate and may run on workers. Published payloads
// must remain immutable; old snapshots own their complete dependency closure.
class AssetStore {
public:
    static std::expected<std::unique_ptr<AssetStore>, AssetError>
    create(std::filesystem::path root, std::size_t maxAssets = 1024);
    ~AssetStore();
    AssetStore(const AssetStore&) = delete;
    AssetStore& operator=(const AssetStore&) = delete;
    std::expected<std::shared_ptr<const MeshAssetVersion>, AssetError>
    publishMesh(std::shared_ptr<const MeshAssetBundle> candidate, std::uint64_t expectedRevision);
    std::expected<std::shared_ptr<const EnvironmentAssetVersion>, AssetError> publishEnvironment(
        std::shared_ptr<const EnvironmentAsset> candidate, std::uint64_t expectedRevision);
    [[nodiscard]] std::shared_ptr<const MeshAssetVersion> currentMesh(const AssetId& id) const;
    [[nodiscard]] std::shared_ptr<const EnvironmentAssetVersion>
    currentEnvironment(const AssetId& id) const;
    // Includes unloads; published version numbers may skip values.
    [[nodiscard]] std::uint64_t revision(const AssetId& id) const;
    // Unload advances revision; tombstones count against maxAssets until destruction, so old
    // publication bases cannot become valid again. External snapshots remain alive.
    bool unload(const AssetId& id);

private:
    struct Impl;
    explicit AssetStore(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::assets
