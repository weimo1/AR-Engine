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
// Private request abstraction enabling deterministic executor tests without sleeps.
// Production SceneAssetLoader::create() wraps assets::AssetRequests directly.
class IMeshRequestClient {
public:
    virtual ~IMeshRequestClient() = default;
    virtual std::expected<assets::AssetRequestHandle, assets::AssetError> requestMesh(
        const std::filesystem::path& reference,
        assets::AssetSubscriber subscriber,
        assets::AssetLoadPolicy policy = assets::AssetLoadPolicy::UsePublished) = 0;
    virtual std::size_t pump(assets::AssetPublicationContext context) = 0;
    [[nodiscard]] virtual std::optional<assets::AssetRequestSnapshot>
    snapshot(assets::AssetRequestHandle handle) const = 0;
    virtual bool release(assets::AssetRequestHandle handle) = 0;
};

// Owner-thread CPU candidate coordinator. No GPU callbacks or mutable Scene access on workers.
class SceneAssetLoader {
public:
    static constexpr std::size_t kMaxInFlightSceneAssets = 4u;

    static std::expected<std::unique_ptr<SceneAssetLoader>, StaticSceneError>
    create(std::filesystem::path root, bool opaque, core::JobSystem& jobs);
    static std::unique_ptr<SceneAssetLoader>
    createWithClient(std::unique_ptr<IMeshRequestClient> client);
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
    // Explicit synchronous entry point reserved for tool/test callers (e.g. spawnMeshNode
    // synchronous API and uncached subtree restore). Interactive editor flows must use
    // beginMeshPrefetch/pollMeshPrefetch instead.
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
    void cancelPendingOpen();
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
    explicit SceneAssetLoader(std::unique_ptr<IMeshRequestClient> requests);
    std::expected<std::size_t, StaticSceneError> schedule(Pending& candidate);
    void release(Pending& candidate);
    std::unique_ptr<IMeshRequestClient> m_requests;
    std::unique_ptr<Pending> m_pending;
    std::map<std::uint64_t, PendingPrefetch> m_prefetches;
    std::map<assets::AssetId, Cached> m_cache;
    std::uint64_t m_nextAttempt = 1;
    std::uint64_t m_nextPrefetchId = 1;
};
} // namespace ar::runtime::detail
