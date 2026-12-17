#pragma once
#include <map>
#include "assets/AssetRequests.h"
#include "runtime/StaticSceneSession.h"

namespace ar::runtime::detail {
StaticSceneError sceneError(scene::FileError error);
struct PreparedSceneAssets {
    scene::StaticScene scene;
    std::filesystem::path source;
    std::map<std::u8string, std::shared_ptr<const assets::StaticMesh>> meshes;
    std::map<std::u8string, std::shared_ptr<const assets::MeshAssetVersion>> versions;
};
// Owner-thread CPU candidate coordinator. No GPU callbacks or mutable Scene access on workers.
class SceneAssetLoader {
public:
    static std::expected<std::unique_ptr<SceneAssetLoader>, StaticSceneError>
    create(std::filesystem::path root, bool opaque, core::JobSystem& jobs);
    ~SceneAssetLoader();
    std::expected<std::uint64_t, StaticSceneError> begin(const std::filesystem::path& source);
    std::expected<std::optional<PreparedSceneAssets>, StaticSceneError> takeReady();
    struct LoadedMesh {
        std::shared_ptr<const assets::StaticMesh> mesh;
        std::shared_ptr<const assets::MeshAssetVersion> version;
    };
    enum class MeshPrefetchState : std::uint8_t {
        Pending = 0u,
        Ready = 1u,
        Failed = 2u,
        Stale = 3u,
        Unknown = 4u,
    };
    struct MeshPrefetchPoll {
        MeshPrefetchState state = MeshPrefetchState::Unknown;
        std::filesystem::path reference;
        std::optional<LoadedMesh> loaded;
        std::optional<StaticSceneError> error;
    };
    std::expected<LoadedMesh, StaticSceneError>
    loadSingleMesh(const std::filesystem::path& reference);
    std::expected<std::uint64_t, StaticSceneError>
    beginMeshPrefetch(const std::filesystem::path& reference, std::uint64_t sceneGeneration);
    MeshPrefetchPoll
    pollMeshPrefetch(std::uint64_t requestId, std::uint64_t currentSceneGeneration);
    void cancelMeshPrefetch(std::uint64_t requestId);
    void cancelAllMeshPrefetches();
    [[nodiscard]] bool hasPendingMeshPrefetches() const noexcept {
        return !m_prefetches.empty();
    }
    [[nodiscard]] bool pending() const noexcept {
        return m_pending != nullptr;
    }
    void cancel();

private:
    struct PendingPrefetch {
        std::filesystem::path reference;
        std::uint64_t sceneGeneration = 0u;
        assets::AssetRequestHandle handle{};
    };
    struct Resource {
        std::filesystem::path reference;
        std::uint64_t firstNode = 0;
        std::optional<assets::AssetRequestHandle> handle;
        std::shared_ptr<const assets::MeshAssetVersion> version;
    };
    struct Pending {
        scene::StaticScene scene;
        std::filesystem::path source;
        std::uint64_t attempt;
        std::map<std::u8string, Resource> resources;
    };
    struct Cached {
        std::weak_ptr<const assets::MeshAssetVersion> version;
        std::weak_ptr<const assets::StaticMesh> mesh;
    };
    explicit SceneAssetLoader(std::unique_ptr<assets::AssetRequests> requests);
    std::expected<void, StaticSceneError> schedule(Pending& candidate);
    void release(Pending& candidate);
    std::unique_ptr<assets::AssetRequests> m_requests;
    std::unique_ptr<Pending> m_pending;
    std::map<std::uint64_t, PendingPrefetch> m_prefetches;
    std::map<assets::AssetId, Cached> m_cache;
    std::uint64_t m_nextAttempt = 1;
    std::uint64_t m_nextPrefetchId = 1;
};
} // namespace ar::runtime::detail
