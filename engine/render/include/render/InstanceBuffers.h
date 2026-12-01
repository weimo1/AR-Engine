#pragma once

#include <cstdint>
#include <expected>
#include <memory>
#include <span>

#include "render/InstanceTable.h"
#include "rhi/Handles.h"

namespace ar::rhi {
class Device;
}
namespace ar::render {
struct InstanceBufferView {
    rhi::BufferHandle buffer{};
    std::uint32_t capacity = 0;
    std::uint32_t instanceCount = 0;
    std::uint64_t revision = 0;
};
struct InstanceBufferUpdate {
    InstanceBufferView view{};
    rhi::SyncPoint ready{};
    std::uint64_t uploadedBytes = 0;
    bool fullUpload = false;
};
// Owner-thread GPU counterpart to InstanceTable. Device AND table must outlive this object.
// Exclusive acknowledgement owner: do not call table.commit() while this object is attached.
// Each slot owns a device-local SSBO and a persistently mapped staging buffer.
class InstanceBuffers {
public:
    [[nodiscard]] static std::expected<std::unique_ptr<InstanceBuffers>, core::Error>
    create(rhi::Device& device, InstanceTable& table);
    ~InstanceBuffers();
    InstanceBuffers(const InstanceBuffers&) = delete;
    InstanceBuffers& operator=(const InstanceBuffers&) = delete;
    // completed must be a genuine QueueScheduler completion snapshot (stale is conservative).
    // Rejects an in-use slot before changing its table baseline. Submits copies on
    // Graphics only; consumers must also use Graphics. Imports use MemoryRead/AllCommands.
    [[nodiscard]] std::expected<InstanceBufferUpdate, core::Error>
    update(std::uint32_t slot, std::span<const std::uint64_t, rhi::kMaxPhysicalQueues> completed);
    // Borrow valid until the next successful growth or destruction. Call after every successful
    // consumer submission, before update(), including readbacks. No unsubmitted consumer may
    // remain recorded across update(). RHI tracks native resource retirement independently.
    [[nodiscard]] std::expected<void, core::Error>
    recordUse(std::uint32_t slot, rhi::SyncPoint point);
    [[nodiscard]] std::expected<InstanceBufferView, core::Error> view(std::uint32_t slot) const;

private:
    struct Impl;
    explicit InstanceBuffers(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> m_impl;
};
} // namespace ar::render
