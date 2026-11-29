#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct ImageDesc {
    ImageType type = ImageType::Image2D;
    Format format = Format::Rgba8Unorm;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t depth = 1u;
    std::uint32_t mipLevels = 1u;
    std::uint32_t arrayLayers = 1u;
    SampleCount samples = SampleCount::Count1;
    ImageUsage usage = ImageUsage::Sampled;
    std::string_view debugName{};
};

enum class ImageViewType : std::uint8_t {
    View2D = 0u,
    View2DArray = 1u,
    ViewCube = 2u,
    ViewCubeArray = 3u,
    View3D = 4u,
};

struct ImageViewDesc {
    ImageHandle image{};
    ImageViewType viewType = ImageViewType::View2D;
    Format format = Format::Undefined; // Undefined inherits parent image format
    SubresourceRange range{};
    std::string_view debugName{};
};

struct ImageInfo {
    ImageType type = ImageType::Image2D;
    Format format = Format::Undefined;
    std::uint32_t width = 0u;
    std::uint32_t height = 0u;
    std::uint32_t depth = 1u;
    std::uint32_t mipLevels = 1u;
    std::uint32_t arrayLayers = 1u;
    SampleCount samples = SampleCount::Count1;
    ImageUsage usage = ImageUsage::None;
    bool external = false;
};

// Committed per-(aspect, mip, layer) state of a persistent image.
struct SubresourceState {
    ImageLayout layout = ImageLayout::Undefined;
    PipelineStage stage = PipelineStage::None;
    AccessFlags access = AccessFlags::None;
    std::uint32_t queueFamily = kQueueFamilyIgnored;
    SyncPoint lastUse{};

    constexpr bool operator==(const SubresourceState&) const noexcept = default;
};

// Uncommitted state transition recorded during command encoding; published into ImageStore ONLY
// after QueueScheduler::submit() succeeds (discarded on abort or submit failure).
struct ImageStateDelta {
    ImageHandle image{};
    SubresourceRange range{};
    SubresourceState finalState{};
};

// Coalesced subresource state range snapshot for RenderGraph import.
struct SubresourceStateSpan {
    SubresourceRange range{};
    SubresourceState state{};
};

// Owns persistent VMA-allocated images, dependent ImageViewCache, explicit ImageViews, and
// per-(aspect, mip, layer) TrackedResourceState.
// Destroying an ImageHandle immediately invalidates the image and cascades retirement to all
// dependent views (and any registered dependent bindless slots) through RetireQueue.
// Threading: device owner thread only.
class ImageStore {
public:
    struct Impl;

    explicit ImageStore(std::unique_ptr<Impl> impl) noexcept;
    ~ImageStore();

    ImageStore(const ImageStore&) = delete;
    ImageStore& operator=(const ImageStore&) = delete;

    [[nodiscard]] std::expected<ImageHandle, core::Error> create(const ImageDesc& desc);
    [[nodiscard]] std::expected<void, core::Error> destroy(ImageHandle handle);

    [[nodiscard]] std::expected<ImageViewHandle, core::Error> createView(const ImageViewDesc& desc);
    [[nodiscard]] std::expected<void, core::Error> destroyView(ImageViewHandle handle);

    // Dependent ViewCache helpers: views are lazily created, deduplicated by
    // subresource/format/type, and automatically cascade-retired when the parent ImageHandle is
    // destroyed.
    [[nodiscard]] std::expected<ImageViewHandle, core::Error> getDefaultView(ImageHandle image);
    [[nodiscard]] std::expected<ImageViewHandle, core::Error> getOrCreateSubView(
        ImageHandle image,
        const SubresourceRange& range,
        Format formatOverride = Format::Undefined,
        std::optional<ImageViewType> viewTypeOverride = std::nullopt);

    // Per-(aspect, mip, layer) committed state queries (mutations occur ONLY inside RHI submission
    // paths after QueueScheduler::submit() succeeds).
    [[nodiscard]] std::optional<SubresourceState> querySubresourceState(
        ImageHandle image,
        ImageAspect aspect,
        std::uint32_t mipLevel,
        std::uint32_t arrayLayer) const noexcept;
    [[nodiscard]] std::vector<SubresourceStateSpan> snapshotStates(ImageHandle image) const;

    [[nodiscard]] bool isValid(ImageHandle handle) const noexcept;
    [[nodiscard]] bool isViewValid(ImageViewHandle handle) const noexcept;
    [[nodiscard]] std::optional<ImageInfo> info(ImageHandle handle) const noexcept;

    void setDebugName(ImageHandle handle, std::string_view name) const noexcept;
    [[nodiscard]] std::size_t liveImageCount() const noexcept;
    [[nodiscard]] std::size_t liveViewCount() const noexcept;

private:
    friend struct detail::RhiAccess;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
