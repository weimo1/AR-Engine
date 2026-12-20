#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "InstanceGpu.h"
#include "core/Error.h"
#include "core/Uuid.h"
#include "render/RenderWorld.h"

namespace ar::render {
// Immutable CPU draw order. Object IDs and records always use the same dense index.
struct FrozenInstances {
    std::vector<gpu::InstanceGpu> records;
    std::vector<std::uint64_t> ids;
};

struct InstanceUploadRange {
    std::uint32_t firstInstance = 0;
    std::uint32_t count = 0;
    std::uint32_t packedOffset = 0;
};
class InstanceTable;
// Owns an immutable snapshot. Moving invalidates the source. No GPU work occurs here.
class InstanceUploadPlan {
public:
    InstanceUploadPlan(const InstanceUploadPlan&) = delete;
    InstanceUploadPlan& operator=(const InstanceUploadPlan&) = delete;
    InstanceUploadPlan(InstanceUploadPlan&& other) noexcept;
    InstanceUploadPlan& operator=(InstanceUploadPlan&& other) noexcept;
    [[nodiscard]] std::uint32_t slot() const noexcept {
        return m_slot;
    }
    [[nodiscard]] std::uint32_t instanceCount() const noexcept {
        return m_count;
    }
    [[nodiscard]] std::uint64_t revision() const noexcept {
        return m_revision;
    }
    [[nodiscard]] bool changed() const noexcept {
        return m_full || m_revision != m_base;
    }
    [[nodiscard]] std::span<const InstanceUploadRange> ranges() const noexcept {
        return m_ranges;
    }
    [[nodiscard]] std::span<const gpu::InstanceGpu> records() const noexcept {
        return m_records;
    }

private:
    friend class InstanceTable;
    InstanceUploadPlan() = default;
    core::Uuid m_owner{};
    std::uint32_t m_slot = 0, m_count = 0;
    std::uint64_t m_base = 0, m_revision = 0;
    bool m_full = false;
    std::vector<InstanceUploadRange> m_ranges;
    std::vector<gpu::InstanceGpu> m_records;
};
// Owner-thread CPU SoA mirror. Handles are runtime-only; object IDs belong to one scene.
class InstanceTable {
public:
    static std::expected<std::unique_ptr<InstanceTable>, core::Error>
    create(std::uint32_t frameSlots);
    // Explicit CPU candidate fork preserves handles and baselines, with a new plan-owner UUID.
    [[nodiscard]] std::unique_ptr<InstanceTable> fork() const;
    ~InstanceTable();
    InstanceTable(const InstanceTable&) = delete;
    InstanceTable& operator=(const InstanceTable&) = delete;
    [[nodiscard]] std::expected<RenderInstanceHandle, core::Error>
    upsert(std::uint64_t objectId, const gpu::InstanceGpu& value);
    [[nodiscard]] std::expected<void, core::Error> erase(RenderInstanceHandle handle);
    [[nodiscard]] std::expected<void, core::Error> clear();
    [[nodiscard]] std::optional<RenderInstanceHandle> find(std::uint64_t objectId) const;
    [[nodiscard]] std::optional<std::uint32_t> indexOf(RenderInstanceHandle handle) const;
    [[nodiscard]] std::optional<gpu::InstanceGpu> read(RenderInstanceHandle handle) const;
    [[nodiscard]] std::shared_ptr<const FrozenInstances> freeze() const;
    [[nodiscard]] std::uint32_t size() const noexcept;
    [[nodiscard]] std::uint32_t frameSlots() const noexcept;
    [[nodiscard]] std::uint64_t estimatedMemoryBytes() const noexcept;
    // Pure snapshot: no acknowledgement, upload or queue wait. fullUpload is used after allocation.
    [[nodiscard]] std::expected<InstanceUploadPlan, core::Error>
    prepare(std::uint32_t slot, bool fullUpload = false) const;
    // Validate before recording. A slot's plans must be submitted serially by its GPU owner.
    [[nodiscard]] std::expected<void, core::Error> validate(const InstanceUploadPlan& plan) const;
    // Call ONLY after successful GPU submit, never merely after preparing/copying staging bytes.
    [[nodiscard]] std::expected<void, core::Error> commit(const InstanceUploadPlan& plan);

private:
    struct Impl;
    explicit InstanceTable(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
