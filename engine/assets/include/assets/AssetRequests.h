#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

#include "assets/AssetStore.h"
#include "core/Handle.h"

namespace ar::core {
class JobSystem;
}

namespace ar::assets {
struct AssetRequestTag {
    static constexpr std::uint8_t kTagId = 48u;
};
using AssetRequestHandle = core::Handle<AssetRequestTag>;

enum class AssetRequestState : std::uint8_t { Pending, CpuReady, Failed, Cancelled, Stale };
enum class AssetLoadPolicy : std::uint8_t { UsePublished, Reload };

struct AssetSubscriber {
    // Zero generation/target opts out of that publication check.
    std::uint64_t generation = 0;
    std::uint64_t target = 0;
    std::uint64_t editSequence = 0;
};
struct AssetTargetRevision {
    std::uint64_t target = 0;
    std::uint64_t editSequence = 0;
};
struct AssetPublicationContext {
    std::uint64_t generation = 0;
    // Missing target means deleted. Targets must be unique within this borrowed span.
    std::span<const AssetTargetRevision> targets;
};
struct AssetRequestSnapshot {
    AssetRequestState state = AssetRequestState::Pending;
    // Canonical root-relative identity; scoped to this service's fixed root and import mode.
    std::filesystem::path reference;
    AssetKind kind = AssetKind::Mesh;
    AssetSubscriber subscriber;
    std::uint64_t jobId = 0;
    // Worker import time, excluding queue/pump delay; cached deliveries report zero.
    double importMs = 0;
    // Geometry convenience view of meshVersion; resolve textures in that version's closure.
    std::shared_ptr<const MeshAsset> mesh;
    std::shared_ptr<const MeshAssetVersion> meshVersion;
    std::shared_ptr<const EnvironmentAssetVersion> environmentVersion;
    std::optional<AssetError> error;
};
struct AssetRequestsConfig {
    std::filesystem::path root;
    StaticMaterialMode materialMode = StaticMaterialMode::Opaque;
    std::size_t maxRequests = 1024;
    // Includes cancelling jobs until terminal. New jobs reclaim terminal unsubscribed work;
    // finished jobs with subscribers still require pump(context) to decide publication.
    std::size_t maxJobs = 128;
    std::size_t maxAssets = 1024;
    HdrDecodeLimits environmentLimits{};
};

// Owner-thread service. JobSystem is borrowed and must outlive this object.
// Workers own their decoder and never access this service or publish CPU/GPU state.
// Only active, not-yet-completed jobs are shared. Published versions are reused by default.
class AssetRequests {
public:
    static std::expected<std::unique_ptr<AssetRequests>, AssetError>
    create(core::JobSystem& jobs, AssetRequestsConfig config);
    ~AssetRequests();
    AssetRequests(const AssetRequests&) = delete;
    AssetRequests& operator=(const AssetRequests&) = delete;

    std::expected<AssetRequestHandle, AssetError> requestMesh(
        const std::filesystem::path& reference,
        AssetSubscriber subscriber = {},
        AssetLoadPolicy policy = AssetLoadPolicy::UsePublished);
    std::expected<AssetRequestHandle, AssetError> requestEnvironment(
        const std::filesystem::path& reference,
        AssetSubscriber subscriber = {},
        AssetLoadPolicy policy = AssetLoadPolicy::UsePublished);
    [[nodiscard]] std::shared_ptr<const MeshAssetVersion> publishedMesh(const AssetId& id) const;
    [[nodiscard]] std::shared_ptr<const EnvironmentAssetVersion>
    publishedEnvironment(const AssetId& id) const;
    // Cancels pending deliveries for this identity, invalidates old publication bases and releases
    // only the store's current version. External snapshots remain valid.
    bool unload(const AssetId& id);
    [[nodiscard]] std::optional<AssetRequestSnapshot> snapshot(AssetRequestHandle handle) const;
    bool cancel(AssetRequestHandle handle);
    bool release(AssetRequestHandle handle);
    // Publishes completed jobs against CURRENT generation/target revisions. Returns terminal
    // SUBSCRIPTION count, including cache deliveries, failures and stale results.
    // Context is used only during this call. Pending remains Pending until pump, even if done.
    std::size_t pump(AssetPublicationContext context = {});
    // Cancels and joins accepted work without requiring pump; invalidates all handles.
    // Decoding is cooperatively cancelled before/after synchronous IO, never forcibly interrupted.
    void close();

private:
    std::expected<AssetRequestHandle, AssetError> request(
        AssetKind kind,
        const std::filesystem::path& reference,
        AssetSubscriber subscriber,
        AssetLoadPolicy policy);
    struct Impl;
    explicit AssetRequests(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::assets
