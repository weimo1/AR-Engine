#pragma once

#include <cstddef>
#include <expected>
#include <span>
#include <vector>

#include <volk.h>

#include "core/Error.h"
#include "rhi/RhiSession.h"
#include "ResourceLifetime.h"

struct VmaAllocation_T;
struct VmaAllocator_T;

namespace ar::rhi::detail {

// Borrows a live Vulkan device and its parents. Destroy on the session owner thread
// before destroying the device.
class DeviceResources {
public:
    DeviceResources(
        VkInstance instance,
        VkPhysicalDevice physical,
        VkDevice device,
        VkQueue queue,
        std::uint32_t queueFamily,
        std::uint32_t apiVersion,
        bool bufferDeviceAddress = false) noexcept;
    ~DeviceResources();

    DeviceResources(const DeviceResources&) = delete;
    DeviceResources& operator=(const DeviceResources&) = delete;

    std::expected<void, core::Error> prepareCull(
        std::span<const std::byte> planes,
        std::span<const std::byte> objects,
        std::span<const std::uint32_t> shader,
        std::uint32_t capacity,
        std::span<const float> positions = {});
    void recordCull(VkCommandBuffer commands, std::uint32_t objectCount, bool draw) const;
    void drawCull(VkCommandBuffer commands) const;
    std::expected<std::array<std::uint32_t, 2>, core::Error> verifyGpuCull(
        std::span<const std::byte> planes,
        std::span<const std::byte> objects,
        std::span<const std::uint32_t> shader,
        std::span<std::uint32_t> ids,
        std::span<std::array<std::uint32_t, 4>> commands);
    std::expected<LegacyBufferHandle, core::Error> createBuffer(LegacyBufferDesc desc);
    std::expected<void, core::Error>
    writeBuffer(LegacyBufferHandle handle, std::uint64_t offset, std::span<const std::byte> bytes);
    std::expected<void, core::Error>
    readBuffer(LegacyBufferHandle handle, std::uint64_t offset, std::span<std::byte> bytes);
    std::expected<void, core::Error> destroyBuffer(LegacyBufferHandle handle);
    std::expected<LegacyImageHandle, core::Error>
    createImage(LegacyImageDesc desc, bool mutableSrgb = false);
    std::expected<LegacyImageViewHandle, core::Error>
    createImageView(LegacyImageHandle image, VkFormat formatOverride = VK_FORMAT_UNDEFINED);
    std::expected<LegacyImageHandle, core::Error> createSampledImage(
        LegacyImageDesc desc, std::span<const std::byte> pixels, bool mutableSrgb = false);
    std::expected<VkImageView, core::Error> retainSampledView(LegacyImageViewHandle view);
    void releaseSampledView(VkImageView view) noexcept;
    std::expected<VkImage, core::Error> retainSampledImage(LegacyImageHandle handle);
    void releaseSampledImage(LegacyImageHandle handle) noexcept;
    struct Attachment {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
        VkImageView view = VK_NULL_HANDLE;
    };
    struct EnvironmentResources {
        Attachment diffuse{};
        Attachment specular{};
        Attachment brdf{};
        Attachment skybox{};
        std::uint32_t specularMipCount = 5u;
        bool ownsSkybox = false;

        [[nodiscard]] const Attachment& effectiveSkybox() const noexcept {
            return (ownsSkybox && skybox.image != VK_NULL_HANDLE) ? skybox : specular;
        }
        [[nodiscard]] std::uint32_t effectiveSkyboxMipCount() const noexcept {
            return (ownsSkybox && skybox.image != VK_NULL_HANDLE) ? 1u : specularMipCount;
        }
    };

    std::expected<Attachment, core::Error> createAttachment(
        VkExtent2D extent,
        VkFormat format,
        VkImageAspectFlags aspect,
        VkImageUsageFlags usage,
        std::uint32_t mipCount = 1,
        bool cube = false);
    void destroyAttachment(Attachment& attachment) noexcept;

    [[nodiscard]] VmaAllocator_T* allocator() const noexcept {
        return m_allocator;
    }
    void markExternalLost() noexcept {
        m_transferLost = true;
    }
    void markExternalPending() noexcept {
        m_pendingTransfer = true;
    }
    std::expected<void, core::Error> destroyImageView(LegacyImageViewHandle handle);
    std::expected<void, core::Error> destroyImage(LegacyImageHandle handle);
    std::expected<TransferToken, core::Error>
        uploadBuffer(LegacyBufferHandle, std::span<const std::byte>);
    std::expected<TransferToken, core::Error>
        uploadImage(LegacyImageHandle, std::span<const std::byte>);
    std::expected<void, core::Error> readbackBuffer(LegacyBufferHandle, std::span<std::byte>);
    std::expected<void, core::Error> readbackImage(LegacyImageHandle, std::span<std::byte>);
    std::expected<bool, core::Error> pollTransfer(TransferToken);
    std::expected<void, core::Error> waitTransfer(TransferToken);
    std::expected<bool, core::Error> settleTransfer(bool wait);
    [[nodiscard]] bool hasPendingTransfer() const noexcept {
        return m_pendingTransfer;
    }
    void abandon() noexcept {
        m_allocator = nullptr;
    }

private:
    friend class DescriptorHeapTable;
    friend class OverlayDraw;
    friend class StaticSceneDraw;
    friend class StaticSceneIndirect;
    struct BufferSlot {
        VkBuffer buffer = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
        LegacyBufferDesc desc{};
        ResourceLifetime lifetime;
        bool uploaded = false;
    };

    struct ImageSlot {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
        ResourceLifetime lifetime;
        LegacyImageDesc desc{};
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        std::size_t bindingReferences = 0;
        bool mutableSrgb = false;
    };

    struct ViewSlot {
        VkImageView view = VK_NULL_HANDLE;
        LegacyImageHandle image{};
        std::size_t bindingReferences = 0;
        ResourceLifetime lifetime;
    };

    std::expected<void, core::Error> ensureAllocator();
    VkDeviceSize bufferSizeLimit();
    std::expected<BufferSlot, core::Error>
    allocateBuffer(LegacyBufferDesc desc, VkBufferUsageFlags extraUsage = 0);
    void freeStaging() noexcept;
    void collectRetired() noexcept;
    std::expected<void, core::Error>
    writeAllocation(VmaAllocation_T*, std::uint64_t, std::span<const std::byte>);
    std::expected<void, core::Error>
    readAllocation(VmaAllocation_T*, std::uint64_t, std::span<std::byte>);
    std::expected<void, core::Error> ensureTransferCommands();
    std::expected<TransferToken, core::Error> transfer(
        VkBuffer buffer,
        ImageSlot* image,
        std::span<const std::byte> input,
        std::span<std::byte> output,
        bool hostVisibleDestination = false,
        VkImageLayout finalImageLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        std::span<const VkBufferImageCopy> uploadRegions = {});
    std::expected<BufferSlot*, core::Error>
    validateAccess(LegacyBufferHandle handle, std::uint64_t offset, std::size_t bytes);

    void clearCullResources() noexcept;
    std::array<BufferSlot, 5> m_cullBuffers{};
    BufferSlot m_cullVertices{};
    VkDescriptorSetLayout m_cullSetLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_cullPool = VK_NULL_HANDLE;
    VkPipelineLayout m_cullLayout = VK_NULL_HANDLE;
    VkDescriptorSet m_cullSet = VK_NULL_HANDLE;
    std::uint32_t m_cullCapacity = 0;
    VkPipeline m_cullPipeline = VK_NULL_HANDLE;

    VkInstance m_instance;
    VkPhysicalDevice m_physical;
    VkDevice m_device;
    VkQueue m_queue;
    std::uint32_t m_queueFamily;
    std::uint32_t m_apiVersion;
    bool m_bufferDeviceAddress = false;
    VkDeviceSize m_maxBufferSize = 0;
    VmaAllocator_T* m_allocator = nullptr;
    std::vector<BufferSlot> m_buffers;
    std::vector<ImageSlot> m_images;
    std::vector<ViewSlot> m_views;
    VkCommandPool m_transferPool = VK_NULL_HANDLE;
    VkCommandBuffer m_transferCommands = VK_NULL_HANDLE;
    VkFence m_transferFence = VK_NULL_HANDLE;
    BufferSlot m_staging{};
    std::uint64_t m_firstTransfer = 0;
    std::uint64_t m_lastTransfer = 0;
    std::uint64_t m_completedTransfer = 0;
    bool m_pendingTransfer = false;
    VkBuffer m_transferBuffer = VK_NULL_HANDLE;
    VkImage m_transferImage = VK_NULL_HANDLE;
    bool m_readbackNeedsStaging = false;
    bool m_transferLost = false;
};

} // namespace ar::rhi::detail
