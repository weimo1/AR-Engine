#pragma once
#include "core/Uuid.h"
#include "rhi/Handles.h"
#include "render/scene/StaticSceneDrawData.h"
namespace ar::rhi {
class Device;
}
namespace ar::render {
// Immutable lease. The CPU asset and GPU buffers remain owned until all leases are released.
class MeshAllocation {
public:
    ~MeshAllocation();
    [[nodiscard]] StaticMeshRange range() const noexcept;
    [[nodiscard]] rhi::BufferHandle vertices() const noexcept;
    [[nodiscard]] rhi::BufferHandle indices() const noexcept;

private:
    friend class MeshPool;
    struct Impl;
    explicit MeshAllocation(std::shared_ptr<Impl> impl);
    std::shared_ptr<Impl> m_impl;
};
// Owner-thread append-only geometry pool. Device outlives this object and every lease.
// GPU consumers use Graphics only.
// Capacities are element counts; exhaustion preserves all published ranges. No range recycling.
struct MeshPoolCapacity {
    std::uint32_t vertices = 0, indices = 0, usedVertices = 0, usedIndices = 0;
};
class MeshPool {
public:
    static std::expected<std::unique_ptr<MeshPool>, core::Error>
    create(rhi::Device&, std::uint32_t vertexCapacity, std::uint32_t indexCapacity);
    // Candidate cache shares buffers and their append-only allocator with sibling candidates.
    // Failed pre-submit reservations roll back; published ranges are never recycled.
    [[nodiscard]] std::expected<std::unique_ptr<MeshPool>, core::Error> fork() const;
    [[nodiscard]] MeshPoolCapacity capacity() const noexcept;
    [[nodiscard]] rhi::BufferHandle vertices() const noexcept;
    [[nodiscard]] rhi::BufferHandle indices() const noexcept;
    ~MeshPool();
    MeshPool(const MeshPool&) = delete;
    MeshPool& operator=(const MeshPool&) = delete;
    // Asset UUID/version must identify one immutable CPU object throughout this pool's lifetime.
    [[nodiscard]] std::expected<std::shared_ptr<const MeshAllocation>, core::Error> acquire(
        core::Uuid asset, std::uint64_t version, std::shared_ptr<const assets::StaticMesh> source);
    [[nodiscard]] std::uint64_t uploadedBytes() const noexcept;
    [[nodiscard]] std::size_t meshCount() const noexcept;

private:
    struct Impl;
    explicit MeshPool(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
