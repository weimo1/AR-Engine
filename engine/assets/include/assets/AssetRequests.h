#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>

#include "assets/StaticAssetCache.h"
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
    AssetSubscriber subscriber;
    std::uint64_t jobId = 0;
    std::shared_ptr<const StaticMesh> mesh;
    std::optional<AssetError> error;
};
struct AssetRequestsConfig {
    std::filesystem::path root;
    StaticMaterialMode materialMode = StaticMaterialMode::Opaque;
    std::size_t maxRequests = 1024;
    // Includes cancelling jobs until they have completed and pump has drained them.
    std::size_t maxJobs = 128;
};

// Owner-thread service. JobSystem is borrowed and must outlive this object.
// Workers own their decoder and never access this service or publish CPU/GPU state.
// Only active, not-yet-completed jobs are shared; completed results are not cached here.
class AssetRequests {
public:
    static std::expected<std::unique_ptr<AssetRequests>, AssetError>
    create(core::JobSystem& jobs, AssetRequestsConfig config);
    ~AssetRequests();
    AssetRequests(const AssetRequests&) = delete;
    AssetRequests& operator=(const AssetRequests&) = delete;

    std::expected<AssetRequestHandle, AssetError>
    requestMesh(const std::filesystem::path& reference, AssetSubscriber subscriber = {});
    [[nodiscard]] std::optional<AssetRequestSnapshot> snapshot(AssetRequestHandle handle) const;
    bool cancel(AssetRequestHandle handle);
    bool release(AssetRequestHandle handle);
    // Publishes completed jobs against CURRENT generation/target revisions. Returns terminal count.
    // Context is used only during this call. Pending remains Pending until pump, even if done.
    std::size_t pump(AssetPublicationContext context = {});
    // Cancels and joins accepted work without requiring pump; invalidates all handles.
    // Decoding is cooperatively cancelled before/after synchronous IO, never forcibly interrupted.
    void close();

private:
    struct Impl;
    explicit AssetRequests(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::assets
