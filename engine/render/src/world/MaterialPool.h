#pragma once
#include <optional>
#include "core/Uuid.h"
#include <span>
#include "MaterialGpu.h"
#include "render/scene/StaticSceneDrawData.h"
#include "rhi/Handles.h"
namespace ar::rhi {
class Device;
}
namespace ar::render {
// Immutable row/texture lease set for a complete world version.
class MaterialSnapshot {
public:
    ~MaterialSnapshot();
    [[nodiscard]] core::Uuid lineage() const noexcept;
    [[nodiscard]] std::uint64_t revision() const noexcept;
    [[nodiscard]] std::span<const gpu::MaterialGpu> rows() const noexcept;
    [[nodiscard]] std::span<const std::uint64_t> rowRevisions() const noexcept;
    [[nodiscard]] std::span<const rhi::ImageHandle> images() const noexcept;

private:
    friend class MaterialPool;
    struct Impl;
    explicit MaterialSnapshot(std::shared_ptr<Impl>);
    std::shared_ptr<Impl> m_impl;
};
struct MaterialBufferView {
    rhi::BufferHandle buffer{};
    std::uint32_t capacity = 0, materialCount = 0;
    std::uint64_t revision = 0;
    std::span<const rhi::ImageHandle> images{};
};
struct MaterialBufferUpdate {
    MaterialBufferView view{};
    rhi::SyncPoint ready{};
    std::uint64_t uploadedBytes = 0;
    bool fullUpload = false;
};
// Owner-thread CPU material authority; standalone per-slot GPU mirror is lazy on update().
// RenderWorld consumes snapshot() and owns its combined GPU transaction. Device outlives the pool.
// Material indices never move or recycle during this pool's lifetime. CPU sources are immutable.
class MaterialPool {
public:
    static std::expected<std::unique_ptr<MaterialPool>, core::Error>
    create(rhi::Device&, std::uint32_t frameSlots);
    [[nodiscard]] std::expected<std::unique_ptr<MaterialPool>, core::Error>
    fork(bool keepRecords = true) const;
    [[nodiscard]] std::shared_ptr<const MaterialSnapshot> snapshot() const;
    ~MaterialPool();
    MaterialPool(const MaterialPool&) = delete;
    MaterialPool& operator=(const MaterialPool&) = delete;
    // Shared ID updates affect every instance referring to its stable index. Texture candidates
    // upload completely before publishing CPU values; failed candidates preserve the old record.
    [[nodiscard]] std::expected<std::uint32_t, core::Error>
    upsert(std::uint64_t id, const StaticDrawMaterial& material);
    // Explicit independent override, initially sharing immutable textures and parameter values.
    [[nodiscard]] std::expected<std::uint32_t, core::Error>
    clone(std::uint64_t sourceId, std::uint64_t overrideId);
    [[nodiscard]] std::optional<std::uint32_t> indexOf(std::uint64_t id) const;
    [[nodiscard]] std::optional<gpu::MaterialGpu> read(std::uint64_t id) const;
    // Same Graphics-only completion/recordUse contract as InstanceBuffers. images is borrowed
    // until the next successful update of this slot; old slot publications retain old textures.
    [[nodiscard]] std::expected<MaterialBufferUpdate, core::Error>
    update(std::uint32_t slot, std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed);
    [[nodiscard]] std::expected<MaterialBufferView, core::Error> view(std::uint32_t slot) const;
    [[nodiscard]] std::expected<void, core::Error>
    recordUse(std::uint32_t slot, rhi::SyncPoint point);
    [[nodiscard]] std::uint64_t textureUploadBytes() const noexcept;

private:
    struct Impl;
    explicit MaterialPool(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
