#include "world/GpuResources.h"
#include <algorithm>
#include <bit>
#include <limits>
namespace ar::render::detail {
namespace {
std::expected<void, core::Error> settle(rhi::Device& device) {
    auto batch = device.uploader().flush();
    if (!batch) {
        return std::unexpected(batch.error());
    }
    auto acquired = device.uploader().acquireOnGraphics(*batch);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    return device.queues().wait(*acquired);
}
} // namespace
std::expected<std::shared_ptr<GpuBuffer>, core::Error> uploadBuffer(
    rhi::Device& device,
    std::span<const std::byte> bytes,
    rhi::BufferUsage usage,
    std::uint64_t minimumBytes) {
    auto owner = std::make_shared<GpuBuffer>(device);
    auto buffer = device.buffers().create(
        {std::max<std::uint64_t>(bytes.size(), minimumBytes),
         usage | rhi::BufferUsage::TransferDst,
         rhi::MemoryDomain::DeviceLocal});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    owner->handle = *buffer;
    if (!bytes.empty()) {
        if (auto queued = device.uploader().enqueueBufferUpload(*buffer, 0, bytes); !queued) {
            return std::unexpected(queued.error());
        }
        if (auto done = settle(device); !done) {
            return std::unexpected(done.error());
        }
    }
    return owner;
}
std::expected<std::shared_ptr<GpuImage>, core::Error> uploadImage(
    rhi::Device& device,
    const rhi::ImageDesc& desc,
    std::span<const std::byte> bytes,
    std::uint32_t texelBytes,
    bool materialBinding) {
    if (desc.width == 0 || desc.height == 0 || desc.arrayLayers == 0 || texelBytes == 0 ||
        desc.mipLevels == 0 ||
        desc.mipLevels >
            static_cast<std::uint32_t>(std::bit_width(std::max(desc.width, desc.height)))) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Invalid upload dimensions, mip count or texel size"});
    }
    std::uint64_t required = 0;
    for (std::uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
        const auto pixels =
            std::uint64_t(std::max(1u, desc.width >> mip)) * std::max(1u, desc.height >> mip);
        if (pixels > std::numeric_limits<std::uint64_t>::max() / desc.arrayLayers / texelBytes) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "Image upload size overflow"});
        }
        const auto mipBytes = pixels * desc.arrayLayers * texelBytes;
        if (mipBytes > std::numeric_limits<std::uint64_t>::max() - required) {
            return std::unexpected(
                core::Error{
                    core::ErrorCategory::InvalidArguments,
                    core::ErrorStage::Validation,
                    "Image mip chain upload size overflow"});
        }
        required += mipBytes;
    }
    if (required != bytes.size()) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Image upload size does not match complete mip/layer data"});
    }
    auto owner = std::make_shared<GpuImage>(device);
    auto image = device.images().create(desc);
    if (!image) {
        return std::unexpected(image.error());
    }
    owner->handle = *image;
    std::size_t offset = 0;
    for (std::uint32_t mip = 0; mip < desc.mipLevels; ++mip) {
        for (std::uint32_t layer = 0; layer < desc.arrayLayers; ++layer) {
            const auto width = std::max(1u, desc.width >> mip),
                       height = std::max(1u, desc.height >> mip);
            const auto size = std::size_t(width) * height * texelBytes;
            rhi::ImageUploadRegion region{};
            region.mipLevel = mip;
            region.baseArrayLayer = layer;
            region.imageExtent = {width, height, 1};
            if (auto queued = device.uploader().enqueueImageUpload(
                    *image, region, bytes.subspan(offset, size));
                !queued) {
                return std::unexpected(queued.error());
            }
            // Complete each published subresource before advancing. On failure, store destruction
            // retires the handle; recording borrows/submission points protect native resources.
            if (auto done = settle(device); !done) {
                return std::unexpected(done.error());
            }
            offset += size;
        }
    }
    auto view = device.images().getDefaultView(*image);
    if (!view) {
        return std::unexpected(view.error());
    }
    owner->view = *view;
    if (materialBinding) {
        auto binding = device.binding().registerSampledImage(*view);
        if (!binding) {
            return std::unexpected(binding.error());
        }
        owner->binding = *binding;
    }
    return owner;
}
} // namespace ar::render::detail
