#pragma once
#include <memory>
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
std::expected<std::shared_ptr<GpuBuffer>, core::Error> uploadBuffer(
    rhi::Device& device,
    std::span<const std::byte> bytes,
    rhi::BufferUsage usage,
    std::uint64_t minimumBytes);
std::expected<std::shared_ptr<GpuImage>, core::Error> uploadImage(
    rhi::Device& device,
    const rhi::ImageDesc& desc,
    std::span<const std::byte> bytes,
    std::uint32_t texelBytes,
    bool materialBinding);
} // namespace ar::render::detail
