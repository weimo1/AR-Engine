#include "world/GpuResources.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <limits>

#include "RenderTestHooks.h"

namespace ar::render::detail {

namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<std::uint64_t> gUploadFlushCount{0u};
#endif

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
void resetUploadFlushCountForTesting() noexcept {
    gUploadFlushCount.store(0u, std::memory_order_relaxed);
}

std::uint64_t uploadFlushCountForTesting() noexcept {
    return gUploadFlushCount.load(std::memory_order_relaxed);
}
#endif

UploadBatch::~UploadBatch() {
    if (m_queuedCount > 0u) {
        // Drain any partially staged uploads while m_pinnedBuffers/m_pinnedImages still keep
        // their RHI handles alive, preventing expired handles from poisoning AsyncUploader.
        if (auto flushed = m_device.uploader().flush(); flushed && flushed->transferPoint.valid()) {
            static_cast<void>(m_device.queues().wait(flushed->transferPoint));
        }
        m_queuedCount = 0u;
    }
}

std::expected<std::shared_ptr<GpuBuffer>, core::Error> UploadBatch::stageBuffer(
    std::span<const std::byte> bytes, rhi::BufferUsage usage, std::uint64_t minimumBytes) {
    auto owner = std::make_shared<GpuBuffer>(m_device);
    auto buffer = m_device.buffers().create(
        {std::max<std::uint64_t>(bytes.size(), minimumBytes),
         usage | rhi::BufferUsage::TransferDst,
         rhi::MemoryDomain::DeviceLocal});
    if (!buffer) {
        return std::unexpected(buffer.error());
    }
    owner->handle = *buffer;
    if (!bytes.empty()) {
        m_pinnedBuffers.push_back(owner);
        if (auto queued = m_device.uploader().enqueueBufferUpload(*buffer, 0u, bytes); !queued) {
            return std::unexpected(queued.error());
        }
        ++m_queuedCount;
    }
    return owner;
}

std::expected<std::shared_ptr<GpuImage>, core::Error> UploadBatch::stageImage(
    const rhi::ImageDesc& desc,
    std::span<const std::byte> bytes,
    std::uint32_t texelBytes,
    bool materialBinding) {
    if (desc.width == 0u || desc.height == 0u || desc.arrayLayers == 0u || texelBytes == 0u ||
        desc.mipLevels == 0u ||
        desc.mipLevels >
            static_cast<std::uint32_t>(std::bit_width(std::max(desc.width, desc.height)))) {
        return std::unexpected(
            core::Error{
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "Invalid upload dimensions, mip count or texel size"});
    }
    std::uint64_t required = 0u;
    for (std::uint32_t mip = 0u; mip < desc.mipLevels; ++mip) {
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

    auto owner = std::make_shared<GpuImage>(m_device);
    auto image = m_device.images().create(desc);
    if (!image) {
        return std::unexpected(image.error());
    }
    owner->handle = *image;
    auto view = m_device.images().getDefaultView(*image);
    if (!view) {
        return std::unexpected(view.error());
    }
    owner->view = *view;
    if (materialBinding) {
        auto binding = m_device.binding().registerSampledImage(*view);
        if (!binding) {
            return std::unexpected(binding.error());
        }
        owner->binding = *binding;
    }

    m_pinnedImages.push_back(owner);
    std::size_t offset = 0u;
    for (std::uint32_t mip = 0u; mip < desc.mipLevels; ++mip) {
        for (std::uint32_t layer = 0u; layer < desc.arrayLayers; ++layer) {
            const auto width = std::max(1u, desc.width >> mip);
            const auto height = std::max(1u, desc.height >> mip);
            const auto size = std::size_t(width) * height * texelBytes;
            rhi::ImageUploadRegion region{};
            region.mipLevel = mip;
            region.baseArrayLayer = layer;
            region.imageExtent = {width, height, 1u};
            if (auto queued = m_device.uploader().enqueueImageUpload(
                    *image, region, bytes.subspan(offset, size));
                !queued) {
                return std::unexpected(queued.error());
            }
            ++m_queuedCount;
            offset += size;
        }
    }
    return owner;
}

std::expected<rhi::SyncPoint, core::Error> UploadBatch::commitAsync() {
    if (m_queuedCount == 0u) {
        return rhi::SyncPoint{};
    }
    auto batch = m_device.uploader().flush();
    m_queuedCount = 0u;
    if (!batch) {
        return std::unexpected(batch.error());
    }
#ifdef AR_ENABLE_TEST_HOOKS
    gUploadFlushCount.fetch_add(1u, std::memory_order_relaxed);
#endif
    if (batch->copyCount == 0u) {
        return rhi::SyncPoint{};
    }
    auto acquired = m_device.uploader().acquireOnGraphics(*batch);
    if (!acquired) {
        return std::unexpected(acquired.error());
    }
    return *acquired;
}

std::expected<void, core::Error> UploadBatch::commitAndWait() {
    auto point = commitAsync();
    if (!point) {
        return std::unexpected(point.error());
    }
    if (!point->valid()) {
        return {};
    }
    return m_device.queues().wait(*point);
}

std::expected<std::shared_ptr<GpuBuffer>, core::Error> uploadBuffer(
    rhi::Device& device,
    std::span<const std::byte> bytes,
    rhi::BufferUsage usage,
    std::uint64_t minimumBytes) {
    UploadBatch batch(device);
    auto result = batch.stageBuffer(bytes, usage, minimumBytes);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (auto done = batch.commitAndWait(); !done) {
        return std::unexpected(done.error());
    }
    return result;
}

std::expected<std::shared_ptr<GpuImage>, core::Error> uploadImage(
    rhi::Device& device,
    const rhi::ImageDesc& desc,
    std::span<const std::byte> bytes,
    std::uint32_t texelBytes,
    bool materialBinding) {
    UploadBatch batch(device);
    auto result = batch.stageImage(desc, bytes, texelBytes, materialBinding);
    if (!result) {
        return std::unexpected(result.error());
    }
    if (auto done = batch.commitAndWait(); !done) {
        return std::unexpected(done.error());
    }
    return result;
}

} // namespace ar::render::detail
