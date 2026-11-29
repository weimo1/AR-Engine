#include "vulkan/resources/ImageStore.h"

#include <algorithm>
#include <utility>

#include <vk_mem_alloc.h>

#include "core/Hash.h"
#include "vulkan/VulkanResult.h"
#include "vulkan/core/QueueScheduler.h"
#include "vulkan/resources/VulkanFormat.h"

namespace ar::rhi {

namespace {

core::Error imgError(
    core::ErrorCategory category,
    core::ErrorStage stage,
    std::string message,
    std::optional<core::ErrorOrigin> origin = std::nullopt) {
    return core::Error{category, stage, std::move(message), std::move(origin)};
}

std::optional<core::ErrorOrigin> vkOrigin(VkResult result) {
    return core::ErrorOrigin{"vulkan", static_cast<std::int64_t>(result)};
}

std::uint32_t aspectPlanesForFormat(Format format) noexcept {
    if (isDepthFormat(format) && isStencilFormat(format)) {
        return 2u;
    }
    return 1u;
}

std::optional<std::uint32_t> aspectPlaneIndex(Format format, ImageAspect aspect) noexcept {
    if (isDepthFormat(format)) {
        if (aspect == ImageAspect::Depth) {
            return 0u;
        }
        if (aspect == ImageAspect::Stencil && isStencilFormat(format)) {
            return 1u;
        }
        return std::nullopt;
    }
    if (aspect == ImageAspect::Color) {
        return 0u;
    }
    return std::nullopt;
}

ImageAspect aspectForPlane(Format format, std::uint32_t plane) noexcept {
    if (isDepthFormat(format)) {
        return plane == 0u ? ImageAspect::Depth : ImageAspect::Stencil;
    }
    return ImageAspect::Color;
}

std::size_t subresourceIndex(
    std::uint32_t plane,
    std::uint32_t mip,
    std::uint32_t layer,
    std::uint32_t mipCount,
    std::uint32_t layerCount) noexcept {
    return (static_cast<std::size_t>(plane) * mipCount + mip) * layerCount + layer;
}

std::uint64_t hashViewKey(const ImageStore::Impl::ViewCacheKey& key) noexcept {
    core::HashBuilder hb;
    hb.append(key.viewType)
        .append(key.format)
        .append(key.range.aspectMask)
        .append(key.range.baseMipLevel)
        .append(key.range.levelCount)
        .append(key.range.baseArrayLayer)
        .append(key.range.layerCount);
    return hb.finish();
}

std::expected<SubresourceRange, core::Error>
normalizeSubresourceRange(const ImageInfo& info, const SubresourceRange& raw) {
    SubresourceRange out = raw;
    if (out.aspectMask == ImageAspect::None) {
        out.aspectMask = defaultAspectForFormat(info.format);
    }
    const ImageAspect allowed = defaultAspectForFormat(info.format);
    if (!core::hasAll(allowed, out.aspectMask)) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SubresourceRange::aspectMask is incompatible with parent image format"));
    }
    if (out.baseMipLevel >= info.mipLevels) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SubresourceRange::baseMipLevel out of range"));
    }
    if (out.levelCount == kRemainingMipLevels) {
        out.levelCount = info.mipLevels - out.baseMipLevel;
    }
    if (out.levelCount == 0u || out.levelCount > info.mipLevels - out.baseMipLevel) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SubresourceRange::levelCount out of range"));
    }
    if (out.baseArrayLayer >= info.arrayLayers) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SubresourceRange::baseArrayLayer out of range"));
    }
    if (out.layerCount == kRemainingArrayLayers) {
        out.layerCount = info.arrayLayers - out.baseArrayLayer;
    }
    if (out.layerCount == 0u || out.layerCount > info.arrayLayers - out.baseArrayLayer) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "SubresourceRange::layerCount out of range"));
    }
    return out;
}

} // namespace

std::unique_ptr<ImageStore>
ImageStore::Impl::create(const detail::VulkanDevice& vulkan, RetireQueue& retireQueue) {
    auto impl = std::make_unique<ImageStore::Impl>();
    impl->vulkan = &vulkan;
    impl->retireQueue = &retireQueue;
    return std::make_unique<ImageStore>(std::move(impl));
}

std::optional<ResolvedImage> ImageStore::Impl::resolveImage(ImageHandle handle) const noexcept {
    const ImageEntry* entry = imagePool.tryGet(handle);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return ResolvedImage{entry->image, entry->allocation, entry->info, entry->retireId};
}

std::optional<ResolvedImageView>
ImageStore::Impl::resolveView(ImageViewHandle handle) const noexcept {
    const ViewEntry* entry = viewPool.tryGet(handle);
    if (entry == nullptr) {
        return std::nullopt;
    }
    return ResolvedImageView{
        entry->view,
        entry->parentImage,
        entry->parentVkImage,
        entry->createInfo,
        entry->format,
        entry->viewType,
        entry->range,
        entry->retireId};
}

std::expected<ImageHandle, core::Error> ImageStore::Impl::importExternalImage(
    VkImage image, const ImageInfo& info, std::string_view debugName) {
    ownerThread.assertOwnerThread();
    if (image == VK_NULL_HANDLE || info.width == 0u || info.height == 0u ||
        info.format == Format::Undefined) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "external image import requires valid VkImage, dimensions, and format"));
    }
    ImageEntry entry;
    entry.image = image;
    entry.allocation = nullptr;
    entry.info = info;
    entry.info.external = true;
    entry.retireId = kInvalidRetireRecordId;
    entry.aspectPlaneCount = aspectPlanesForFormat(info.format);
    const std::size_t stateCount =
        static_cast<std::size_t>(entry.aspectPlaneCount) * info.mipLevels * info.arrayLayers;
    entry.subresourceStates.assign(
        stateCount,
        SubresourceState{
            ImageLayout::Undefined,
            PipelineStage::None,
            AccessFlags::None,
            vulkan->caps().graphicsQueueFamily,
            {}});

    if (!debugName.empty()) {
        vulkan->setObjectName(
            VK_OBJECT_TYPE_IMAGE, reinterpret_cast<std::uint64_t>(image), debugName);
    }

    const ImageHandle handle = imagePool.create(std::move(entry));
    if (!handle.valid()) {
        return std::unexpected(imgError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "ImageStore slot pool capacity exhausted"));
    }
    return handle;
}

void ImageStore::Impl::removeExternalImage(ImageHandle handle) {
    ownerThread.assertOwnerThread();
    ImageEntry* entry = imagePool.tryGet(handle);
    if (entry == nullptr || !entry->info.external) {
        return;
    }
    const std::vector<ImageViewHandle> depViews = std::move(entry->dependentViews);
    for (auto& hook : imageDestroyHooks) {
        if (hook) {
            hook(handle, depViews);
        }
    }
    for (const ImageViewHandle vh : depViews) {
        if (ViewEntry* vEntry = viewPool.tryGet(vh); vEntry != nullptr) {
            const RetireRecordId viewRetire = vEntry->retireId;
            static_cast<void>(viewPool.destroy(vh));
            if (viewRetire != kInvalidRetireRecordId) {
                retireQueue->retire(viewRetire);
            }
        }
    }
    static_cast<void>(imagePool.destroy(handle));
}

void ImageStore::Impl::registerImageDestroyHook(DestroyCascadeHook hook) {
    ownerThread.assertOwnerThread();
    imageDestroyHooks.push_back(std::move(hook));
}

void ImageStore::Impl::registerViewDestroyHook(ViewDestroyHook hook) {
    ownerThread.assertOwnerThread();
    viewDestroyHooks.push_back(std::move(hook));
}

ImageStore::ImageStore(std::unique_ptr<Impl> impl) noexcept : m_impl(std::move(impl)) {}

ImageStore::~ImageStore() = default;

std::expected<ImageHandle, core::Error> ImageStore::create(const ImageDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    if (desc.format == Format::Undefined || desc.width == 0u || desc.height == 0u ||
        desc.depth == 0u || desc.mipLevels == 0u || desc.arrayLayers == 0u ||
        desc.usage == ImageUsage::None) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageDesc requires valid format, positive dimensions/mips/layers, and usage"));
    }
    if (desc.type != ImageType::Image3D && desc.depth != 1u) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "non-3D ImageDesc must have depth == 1"));
    }
    if (desc.type == ImageType::Image3D && desc.arrayLayers != 1u) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "3D ImageDesc must have arrayLayers == 1"));
    }
    if (desc.type == ImageType::ImageCube &&
        (desc.arrayLayers < 6u || (desc.arrayLayers % 6u) != 0u || desc.width != desc.height)) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageCube requires square dimensions and arrayLayers as a positive multiple of 6"));
    }
    const std::uint32_t maxMips = calculateMipLevels(desc.width, desc.height, desc.depth);
    if (desc.mipLevels > maxMips) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageDesc::mipLevels exceeds maximum mip chain for dimensions"));
    }

    const VkFormat vkFormat = detail::toVkFormat(desc.format);
    const VkImageType vkType = detail::toVkImageType(desc.type);
    const VkImageUsageFlags vkUsage = detail::toVkImageUsage(desc.usage);
    VkImageCreateFlags createFlags = 0u;
    if (desc.type == ImageType::ImageCube) {
        createFlags |= VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT;
    }
    if (core::hasAny(desc.usage, ImageUsage::MutableFormat)) {
        createFlags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    }

    const auto& idisp = m_impl->vulkan->instanceDispatch();
    if (idisp.getPhysicalDeviceImageFormatProperties != nullptr) {
        VkImageFormatProperties fmtProps{};
        const VkResult support = idisp.getPhysicalDeviceImageFormatProperties(
            m_impl->vulkan->physicalDevice(),
            vkFormat,
            vkType,
            VK_IMAGE_TILING_OPTIMAL,
            vkUsage,
            createFlags,
            &fmtProps);
        if (support != VK_SUCCESS) {
            return std::unexpected(imgError(
                core::ErrorCategory::RequestedApiUnsupported,
                core::ErrorStage::Capability,
                "image format/usage combination unsupported by physical device: " +
                    detail::vkResultName(support),
                vkOrigin(support)));
        }
        if (desc.width > fmtProps.maxExtent.width || desc.height > fmtProps.maxExtent.height ||
            desc.depth > fmtProps.maxExtent.depth || desc.mipLevels > fmtProps.maxMipLevels ||
            desc.arrayLayers > fmtProps.maxArrayLayers) {
            return std::unexpected(imgError(
                core::ErrorCategory::InvalidArguments,
                core::ErrorStage::Validation,
                "ImageDesc dimensions/mips/layers exceed device format limits"));
        }
    }

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.flags = createFlags;
    ici.imageType = vkType;
    ici.format = vkFormat;
    ici.extent = VkExtent3D{desc.width, desc.height, desc.depth};
    ici.mipLevels = desc.mipLevels;
    ici.arrayLayers = desc.arrayLayers;
    ici.samples = detail::toVkSampleCount(desc.samples);
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = vkUsage;
    ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;

    VkImage vkImage = VK_NULL_HANDLE;
    VmaAllocation alloc = nullptr;
    const VkResult res =
        vmaCreateImage(m_impl->vulkan->allocator(), &ici, &aci, &vkImage, &alloc, nullptr);
    if (res != VK_SUCCESS) {
        return std::unexpected(imgError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vmaCreateImage failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    if (!desc.debugName.empty()) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_IMAGE, reinterpret_cast<std::uint64_t>(vkImage), desc.debugName);
    }

    VmaAllocator allocator = m_impl->vulkan->allocator();
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::Image,
        [allocator, vkImage, alloc]() noexcept { vmaDestroyImage(allocator, vkImage, alloc); });

    Impl::ImageEntry entry;
    entry.image = vkImage;
    entry.allocation = alloc;
    entry.info = ImageInfo{
        desc.type,
        desc.format,
        desc.width,
        desc.height,
        desc.depth,
        desc.mipLevels,
        desc.arrayLayers,
        desc.samples,
        desc.usage,
        false};
    entry.retireId = retireId;
    entry.aspectPlaneCount = aspectPlanesForFormat(desc.format);
    const std::size_t stateCount =
        static_cast<std::size_t>(entry.aspectPlaneCount) * desc.mipLevels * desc.arrayLayers;
    entry.subresourceStates.assign(
        stateCount,
        SubresourceState{
            ImageLayout::Undefined,
            PipelineStage::None,
            AccessFlags::None,
            m_impl->vulkan->caps().graphicsQueueFamily,
            {}});

    const ImageHandle handle = m_impl->imagePool.create(std::move(entry));
    if (!handle.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(imgError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "ImageStore slot pool capacity exhausted"));
    }
    return handle;
}

std::expected<void, core::Error> ImageStore::destroy(ImageHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::ImageEntry* entry = m_impl->imagePool.tryGet(handle);
    if (entry == nullptr) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageHandle is invalid or already destroyed"));
    }
    if (entry->info.external) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "external Swapchain images cannot be destroyed through ImageStore::destroy"));
    }

    const RetireRecordId imageRetireId = entry->retireId;
    const std::vector<ImageViewHandle> depViews = std::move(entry->dependentViews);

    // 1. Notify cascade hooks (e.g. BindingSystem retires dependent BindlessSlots FIRST).
    for (auto& hook : m_impl->imageDestroyHooks) {
        if (hook) {
            hook(handle, depViews);
        }
    }

    // 2. Cascade-invalidate & retire every dependent view (cached + explicit).
    for (const ImageViewHandle vh : depViews) {
        if (Impl::ViewEntry* vEntry = m_impl->viewPool.tryGet(vh); vEntry != nullptr) {
            const RetireRecordId viewRetire = vEntry->retireId;
            static_cast<void>(m_impl->viewPool.destroy(vh));
            m_impl->retireQueue->retire(viewRetire);
        }
    }

    // 3. Invalidate & retire parent image (RetireQueue ensures BindlessSlot -> ImageView -> Image).
    static_cast<void>(m_impl->imagePool.destroy(handle));
    m_impl->retireQueue->retire(imageRetireId);
    return {};
}

std::expected<ImageViewHandle, core::Error> ImageStore::createView(const ImageViewDesc& desc) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::ImageEntry* parent = m_impl->imagePool.tryGet(desc.image);
    if (parent == nullptr) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageViewDesc::image handle is invalid or expired"));
    }
    auto normRange = normalizeSubresourceRange(parent->info, desc.range);
    if (!normRange) {
        return std::unexpected(std::move(normRange.error()));
    }
    const Format viewFormat =
        (desc.format == Format::Undefined) ? parent->info.format : desc.format;
    if (viewFormat != parent->info.format &&
        !core::hasAny(parent->info.usage, ImageUsage::MutableFormat)) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "format override requires ImageUsage::MutableFormat on parent image"));
    }
    if (desc.viewType == ImageViewType::ViewCube && normRange->layerCount != 6u) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ViewCube requires layerCount == 6"));
    }
    if (desc.viewType == ImageViewType::ViewCubeArray &&
        (normRange->layerCount < 6u || (normRange->layerCount % 6u) != 0u)) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ViewCubeArray requires layerCount as a positive multiple of 6"));
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = parent->image;
    ivci.viewType = detail::toVkImageViewType(desc.viewType);
    ivci.format = detail::toVkFormat(viewFormat);
    ivci.subresourceRange.aspectMask = detail::toVkImageAspect(normRange->aspectMask);
    ivci.subresourceRange.baseMipLevel = normRange->baseMipLevel;
    ivci.subresourceRange.levelCount = normRange->levelCount;
    ivci.subresourceRange.baseArrayLayer = normRange->baseArrayLayer;
    ivci.subresourceRange.layerCount = normRange->layerCount;

    VkImageView vkView = VK_NULL_HANDLE;
    const VkResult res = m_impl->vulkan->table().vkCreateImageView(
        m_impl->vulkan->vkDevice(), &ivci, nullptr, &vkView);
    if (res != VK_SUCCESS) {
        return std::unexpected(imgError(
            core::ErrorCategory::InitializationFailed,
            core::ErrorStage::Capability,
            "vkCreateImageView failed: " + detail::vkResultName(res),
            vkOrigin(res)));
    }

    if (!desc.debugName.empty()) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_IMAGE_VIEW, reinterpret_cast<std::uint64_t>(vkView), desc.debugName);
    }

    VkDevice device = m_impl->vulkan->vkDevice();
    PFN_vkDestroyImageView destroyFn = m_impl->vulkan->table().vkDestroyImageView;
    const RetireRecordId retireId = m_impl->retireQueue->track(
        RetireResourceKind::ImageView, [device, destroyFn, vkView]() noexcept {
            if (destroyFn != nullptr && vkView != VK_NULL_HANDLE) {
                destroyFn(device, vkView, nullptr);
            }
        });

    Impl::ViewEntry vEntry;
    vEntry.view = vkView;
    vEntry.parentImage = desc.image;
    vEntry.parentVkImage = parent->image;
    vEntry.createInfo = ivci;
    vEntry.format = viewFormat;
    vEntry.viewType = desc.viewType;
    vEntry.range = *normRange;
    vEntry.retireId = retireId;

    const ImageViewHandle vh = m_impl->viewPool.create(vEntry);
    if (!vh.valid()) {
        m_impl->retireQueue->retire(retireId);
        return std::unexpected(imgError(
            core::ErrorCategory::InternalError,
            core::ErrorStage::Capability,
            "ImageStore view slot pool capacity exhausted"));
    }
    parent->dependentViews.push_back(vh);
    return vh;
}

std::expected<void, core::Error> ImageStore::destroyView(ImageViewHandle handle) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::ViewEntry* vEntry = m_impl->viewPool.tryGet(handle);
    if (vEntry == nullptr) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageViewHandle is invalid or already destroyed"));
    }

    const ImageHandle parentHandle = vEntry->parentImage;
    const RetireRecordId retireId = vEntry->retireId;
    const bool wasCached = vEntry->isCached;
    const std::uint64_t cacheHash = vEntry->cacheHash;

    for (auto& hook : m_impl->viewDestroyHooks) {
        if (hook) {
            hook(handle);
        }
    }

    if (Impl::ImageEntry* parent = m_impl->imagePool.tryGet(parentHandle); parent != nullptr) {
        std::erase(parent->dependentViews, handle);
        if (wasCached) {
            if (const auto it = parent->cachedViews.find(cacheHash);
                it != parent->cachedViews.end()) {
                std::erase_if(it->second, [handle](const Impl::ViewCacheEntry& item) {
                    return item.handle == handle;
                });
            }
        }
    }

    static_cast<void>(m_impl->viewPool.destroy(handle));
    m_impl->retireQueue->retire(retireId);
    return {};
}

std::expected<ImageViewHandle, core::Error> ImageStore::getDefaultView(ImageHandle image) {
    m_impl->ownerThread.assertOwnerThread();
    const Impl::ImageEntry* parent = m_impl->imagePool.tryGet(image);
    if (parent == nullptr) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageHandle is invalid or expired"));
    }
    SubresourceRange fullRange;
    fullRange.aspectMask = defaultAspectForFormat(parent->info.format);
    if (isDepthFormat(parent->info.format)) {
        // Default shader/attachment view for depth-stencil targets Depth aspect (stencil views are
        // requested explicitly via getOrCreateSubView).
        fullRange.aspectMask = ImageAspect::Depth;
    }
    fullRange.baseMipLevel = 0u;
    fullRange.levelCount = parent->info.mipLevels;
    fullRange.baseArrayLayer = 0u;
    fullRange.layerCount = parent->info.arrayLayers;
    return getOrCreateSubView(
        image, fullRange, parent->info.format, detail::defaultViewTypeForImage(parent->info));
}

std::expected<ImageViewHandle, core::Error> ImageStore::getOrCreateSubView(
    ImageHandle image,
    const SubresourceRange& range,
    Format formatOverride,
    std::optional<ImageViewType> viewTypeOverride) {
    m_impl->ownerThread.assertOwnerThread();
    Impl::ImageEntry* parent = m_impl->imagePool.tryGet(image);
    if (parent == nullptr) {
        return std::unexpected(imgError(
            core::ErrorCategory::InvalidArguments,
            core::ErrorStage::Validation,
            "ImageHandle is invalid or expired"));
    }

    auto normRange = normalizeSubresourceRange(parent->info, range);
    if (!normRange) {
        return std::unexpected(std::move(normRange.error()));
    }
    const Format resolvedFormat =
        (formatOverride == Format::Undefined) ? parent->info.format : formatOverride;

    ImageViewType resolvedType = ImageViewType::View2D;
    if (viewTypeOverride.has_value()) {
        resolvedType = *viewTypeOverride;
    } else if (parent->info.type == ImageType::Image3D) {
        resolvedType = ImageViewType::View3D;
    } else if (parent->info.type == ImageType::ImageCube && normRange->layerCount == 6u) {
        resolvedType = ImageViewType::ViewCube;
    } else if (
        parent->info.type == ImageType::ImageCube && normRange->layerCount > 6u &&
        (normRange->layerCount % 6u) == 0u) {
        resolvedType = ImageViewType::ViewCubeArray;
    } else if (normRange->layerCount > 1u) {
        resolvedType = ImageViewType::View2DArray;
    }

    const Impl::ViewCacheKey key{resolvedType, resolvedFormat, *normRange};
    const std::uint64_t hash = hashViewKey(key);
    if (const auto it = parent->cachedViews.find(hash); it != parent->cachedViews.end()) {
        for (const auto& item : it->second) {
            if (item.key == key && m_impl->viewPool.tryGet(item.handle) != nullptr) {
                return item.handle;
            }
        }
    }

    ImageViewDesc vDesc;
    vDesc.image = image;
    vDesc.viewType = resolvedType;
    vDesc.format = resolvedFormat;
    vDesc.range = *normRange;
    auto created = createView(vDesc);
    if (!created) {
        return std::unexpected(std::move(created.error()));
    }

    // Re-fetch parent pointer (safe: SlotPool::create on viewPool doesn't touch imagePool)
    if (Impl::ViewEntry* vEntry = m_impl->viewPool.tryGet(*created); vEntry != nullptr) {
        vEntry->isCached = true;
        vEntry->cacheHash = hash;
    }
    parent->cachedViews[hash].push_back(Impl::ViewCacheEntry{key, *created});
    return *created;
}

std::optional<SubresourceState> ImageStore::querySubresourceState(
    ImageHandle image,
    ImageAspect aspect,
    std::uint32_t mipLevel,
    std::uint32_t arrayLayer) const noexcept {
    const Impl::ImageEntry* entry = m_impl->imagePool.tryGet(image);
    if (entry == nullptr || mipLevel >= entry->info.mipLevels ||
        arrayLayer >= entry->info.arrayLayers) {
        return std::nullopt;
    }
    const auto plane = aspectPlaneIndex(entry->info.format, aspect);
    if (!plane.has_value()) {
        return std::nullopt;
    }
    const std::size_t idx = subresourceIndex(
        *plane, mipLevel, arrayLayer, entry->info.mipLevels, entry->info.arrayLayers);
    return entry->subresourceStates[idx];
}

std::vector<SubresourceStateSpan> ImageStore::snapshotStates(ImageHandle image) const {
    std::vector<SubresourceStateSpan> spans;
    const Impl::ImageEntry* entry = m_impl->imagePool.tryGet(image);
    if (entry == nullptr) {
        return spans;
    }
    const std::uint32_t mips = entry->info.mipLevels;
    const std::uint32_t layers = entry->info.arrayLayers;
    for (std::uint32_t plane = 0u; plane < entry->aspectPlaneCount; ++plane) {
        const ImageAspect aspect = aspectForPlane(entry->info.format, plane);
        for (std::uint32_t mip = 0u; mip < mips; ++mip) {
            std::uint32_t layer = 0u;
            while (layer < layers) {
                const SubresourceState& st =
                    entry->subresourceStates[subresourceIndex(plane, mip, layer, mips, layers)];
                std::uint32_t endLayer = layer + 1u;
                while (endLayer < layers && entry->subresourceStates[subresourceIndex(
                                                plane, mip, endLayer, mips, layers)] == st) {
                    ++endLayer;
                }
                const std::uint32_t layerCount = endLayer - layer;
                if (!spans.empty() && spans.back().range.aspectMask == aspect &&
                    spans.back().range.baseArrayLayer == layer &&
                    spans.back().range.layerCount == layerCount &&
                    spans.back().range.baseMipLevel + spans.back().range.levelCount == mip &&
                    spans.back().state == st) {
                    ++spans.back().range.levelCount;
                } else {
                    spans.push_back(
                        SubresourceStateSpan{
                            SubresourceRange{aspect, mip, 1u, layer, layerCount}, st});
                }
                layer = endLayer;
            }
        }
    }
    return spans;
}

void ImageStore::Impl::publishSubmittedStates(std::span<const ImageStateDelta> deltas) {
    ownerThread.assertOwnerThread();
    for (const ImageStateDelta& delta : deltas) {
        ImageEntry* entry = imagePool.tryGet(delta.image);
        if (entry == nullptr) {
            continue;
        }
        auto normRange = normalizeSubresourceRange(entry->info, delta.range);
        if (!normRange) {
            continue;
        }
        const std::uint32_t mips = entry->info.mipLevels;
        const std::uint32_t layers = entry->info.arrayLayers;
        for (std::uint32_t plane = 0u; plane < entry->aspectPlaneCount; ++plane) {
            const ImageAspect planeAspect = aspectForPlane(entry->info.format, plane);
            if (!core::hasAny(normRange->aspectMask, planeAspect)) {
                continue;
            }
            for (std::uint32_t mip = normRange->baseMipLevel;
                 mip < normRange->baseMipLevel + normRange->levelCount;
                 ++mip) {
                for (std::uint32_t layer = normRange->baseArrayLayer;
                     layer < normRange->baseArrayLayer + normRange->layerCount;
                     ++layer) {
                    entry->subresourceStates[subresourceIndex(plane, mip, layer, mips, layers)] =
                        delta.finalState;
                }
            }
        }
    }
}

bool ImageStore::isValid(ImageHandle handle) const noexcept {
    return m_impl->imagePool.tryGet(handle) != nullptr;
}

bool ImageStore::isViewValid(ImageViewHandle handle) const noexcept {
    return m_impl->viewPool.tryGet(handle) != nullptr;
}

std::optional<ImageInfo> ImageStore::info(ImageHandle handle) const noexcept {
    const Impl::ImageEntry* entry = m_impl->imagePool.tryGet(handle);
    return entry != nullptr ? std::optional<ImageInfo>{entry->info} : std::nullopt;
}

void ImageStore::setDebugName(ImageHandle handle, std::string_view name) const noexcept {
    const Impl::ImageEntry* entry = m_impl->imagePool.tryGet(handle);
    if (entry != nullptr) {
        m_impl->vulkan->setObjectName(
            VK_OBJECT_TYPE_IMAGE, reinterpret_cast<std::uint64_t>(entry->image), name);
    }
}

std::size_t ImageStore::liveImageCount() const noexcept {
    return m_impl->imagePool.size();
}

std::size_t ImageStore::liveViewCount() const noexcept {
    return m_impl->viewPool.size();
}

} // namespace ar::rhi
