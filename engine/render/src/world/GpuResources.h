#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <span>
#include <vector>

#include "rhi/Device.h"

namespace ar::render::detail {

struct GpuBuffer {
    rhi::Device& device;
    rhi::BufferHandle handle{};
    explicit GpuBuffer(rhi::Device& owner) : device(owner) {}
    GpuBuffer(const GpuBuffer&) = delete;
    GpuBuffer& operator=(const GpuBuffer&) = delete;
    ~GpuBuffer() {
        if (handle.valid()) {
            static_cast<void>(device.buffers().destroy(handle));
        }
    }
};

struct GpuImage {
    rhi::Device& device;
    rhi::ImageHandle handle{};
    rhi::ImageViewHandle view{};
    rhi::BindingInfo binding{};
    explicit GpuImage(rhi::Device& owner) : device(owner) {}
    GpuImage(const GpuImage&) = delete;
    GpuImage& operator=(const GpuImage&) = delete;
    ~GpuImage() {
        if (binding.valid()) {
            device.binding().unregister(binding.handle);
        }
        if (handle.valid()) {
            static_cast<void>(device.images().destroy(handle));
        }
    }
};

// Batches multiple buffer and multi-mip/layer image uploads into a single AsyncUploader flush,
// Graphics QFOT acquire, and queue synchronization point. If destroyed before commit() with
// already-queued entries, drains the uploader while handles remain pinned so no expired handles
// can ever remain queued.
class UploadBatch {
public:
    explicit UploadBatch(rhi::Device& device) noexcept : m_device(device) {}
    UploadBatch(const UploadBatch&) = delete;
    UploadBatch& operator=(const UploadBatch&) = delete;
    ~UploadBatch();

    [[nodiscard]] std::expected<std::shared_ptr<GpuBuffer>, core::Error> stageBuffer(
        std::span<const std::byte> bytes, rhi::BufferUsage usage, std::uint64_t minimumBytes);

    [[nodiscard]] std::expected<std::shared_ptr<GpuImage>, core::Error> stageImage(
        const rhi::ImageDesc& desc,
        std::span<const std::byte> bytes,
        std::uint32_t texelBytes,
        bool materialBinding);

    // Flushes all staged uploads in one batch, acquires ownership on Graphics, and waits once.
    [[nodiscard]] std::expected<void, core::Error> commitAndWait();

    // Flushes all staged uploads in one batch and acquires ownership on Graphics without blocking.
    // Returns an invalid SyncPoint when no uploads were queued.
    [[nodiscard]] std::expected<rhi::SyncPoint, core::Error> commitAsync();

private:
    rhi::Device& m_device;
    std::vector<std::shared_ptr<GpuBuffer>> m_pinnedBuffers;
    std::vector<std::shared_ptr<GpuImage>> m_pinnedImages;
    std::uint32_t m_queuedCount = 0u;
};

[[nodiscard]] std::expected<std::shared_ptr<GpuBuffer>, core::Error> uploadBuffer(
    rhi::Device& device,
    std::span<const std::byte> bytes,
    rhi::BufferUsage usage,
    std::uint64_t minimumBytes);

[[nodiscard]] std::expected<std::shared_ptr<GpuImage>, core::Error> uploadImage(
    rhi::Device& device,
    const rhi::ImageDesc& desc,
    std::span<const std::byte> bytes,
    std::uint32_t texelBytes,
    bool materialBinding);

} // namespace ar::render::detail
