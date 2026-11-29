#pragma once

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <volk.h>

#include "core/SlotPool.h"
#include "core/ThreadAffinity.h"
#include "rhi/Image.h"
#include "rhi/Queue.h"
#include "vulkan/core/VulkanDevice.h"

struct VmaAllocation_T;

namespace ar::rhi {

struct ResolvedImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation_T* allocation = nullptr;
    ImageInfo info{};
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct ResolvedImageView {
    VkImageView view = VK_NULL_HANDLE;
    ImageHandle parentImage{};
    VkImage parentVkImage = VK_NULL_HANDLE;
    VkImageViewCreateInfo createInfo{};
    Format format = Format::Undefined;
    ImageViewType viewType = ImageViewType::View2D;
    SubresourceRange range{};
    RetireRecordId retireId = kInvalidRetireRecordId;
};

struct ImageStore::Impl {
    using DestroyCascadeHook =
        std::move_only_function<void(ImageHandle, std::span<const ImageViewHandle>)>;
    using ViewDestroyHook = std::move_only_function<void(ImageViewHandle)>;

    struct ViewCacheKey {
        ImageViewType viewType = ImageViewType::View2D;
        Format format = Format::Undefined;
        SubresourceRange range{};
        constexpr bool operator==(const ViewCacheKey&) const noexcept = default;
    };

    struct ViewCacheEntry {
        ViewCacheKey key{};
        ImageViewHandle handle{};
    };

    struct ImageEntry {
        VkImage image = VK_NULL_HANDLE;
        VmaAllocation_T* allocation = nullptr;
        ImageInfo info{};
        RetireRecordId retireId = kInvalidRetireRecordId;
        std::uint32_t aspectPlaneCount = 1u;
        std::vector<SubresourceState> subresourceStates;
        std::unordered_map<std::uint64_t, std::vector<ViewCacheEntry>> cachedViews;
        std::vector<ImageViewHandle> dependentViews;
    };

    struct ViewEntry {
        VkImageView view = VK_NULL_HANDLE;
        ImageHandle parentImage{};
        VkImage parentVkImage = VK_NULL_HANDLE;
        VkImageViewCreateInfo createInfo{};
        Format format = Format::Undefined;
        ImageViewType viewType = ImageViewType::View2D;
        SubresourceRange range{};
        RetireRecordId retireId = kInvalidRetireRecordId;
        bool isCached = false;
        std::uint64_t cacheHash = 0u;
    };

    core::ThreadOwnerGuard ownerThread;
    const detail::VulkanDevice* vulkan = nullptr;
    RetireQueue* retireQueue = nullptr;
    core::SlotPool<ImageEntry, ImageTag> imagePool;
    core::SlotPool<ViewEntry, ImageViewTag> viewPool;
    std::vector<DestroyCascadeHook> imageDestroyHooks;
    std::vector<ViewDestroyHook> viewDestroyHooks;

    [[nodiscard]] static std::unique_ptr<ImageStore>
    create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue);

    [[nodiscard]] std::optional<ResolvedImage> resolveImage(ImageHandle handle) const noexcept;
    [[nodiscard]] std::optional<ResolvedImageView>
    resolveView(ImageViewHandle handle) const noexcept;

    [[nodiscard]] std::expected<ImageHandle, core::Error>
    importExternalImage(VkImage image, const ImageInfo& info, std::string_view debugName = {});
    void removeExternalImage(ImageHandle handle);

    void registerImageDestroyHook(DestroyCascadeHook hook);
    void registerViewDestroyHook(ViewDestroyHook hook);

    // Internal submission-path only: publishes committed subresource states after a real
    // QueueScheduler::submit() succeeds. Never exposed on the public ImageStore interface.
    void publishSubmittedStates(std::span<const ImageStateDelta> deltas);
};

} // namespace ar::rhi
