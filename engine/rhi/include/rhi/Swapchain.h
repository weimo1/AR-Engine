#pragma once

#include <cstdint>
#include <expected>
#include <limits>
#include <memory>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct SwapchainDesc {
    NativeWindowHandle window{};
    Extent2D extent{};
    PresentMode preferredPresentMode = PresentMode::Fifo;
    Format preferredFormat = Format::Bgra8Srgb;
    ImageUsage extraUsage = ImageUsage::None;
    std::uint32_t minImageCount = 3u;
};

enum class SwapchainStatus : std::uint8_t {
    Ok = 0u,
    Suboptimal = 1u,
    OutOfDate = 2u,
    Minimized = 3u,
};

struct SwapchainAcquireResult {
    SwapchainStatus status = SwapchainStatus::OutOfDate;
    ImageHandle image{};
    ImageViewHandle view{};
    Extent2D extent{};
    std::uint32_t imageIndex = (std::numeric_limits<std::uint32_t>::max)();
    Format format = Format::Undefined;

    [[nodiscard]] constexpr bool usable() const noexcept {
        return (status == SwapchainStatus::Ok || status == SwapchainStatus::Suboptimal) &&
               image.valid() && view.valid();
    }
};

// Pure WSI swapchain managing VkSurfaceKHR, VkSwapchainKHR, externally imported swapchain
// ImageHandles, and VK_KHR_swapchain_maintenance1 Present Fences. Contains zero render passes,
// pipelines, or screenshot logic.
// Threading: device owner thread only.
class Swapchain {
public:
    struct Impl;

    ~Swapchain();

    Swapchain(const Swapchain&) = delete;
    Swapchain& operator=(const Swapchain&) = delete;
    Swapchain(Swapchain&&) = delete;
    Swapchain& operator=(Swapchain&&) = delete;

    [[nodiscard]] std::expected<SwapchainAcquireResult, core::Error> acquireNextImage();
    [[nodiscard]] std::expected<SwapchainStatus, core::Error> present(std::uint32_t imageIndex);
    [[nodiscard]] std::expected<SwapchainStatus, core::Error> resize(Extent2D newExtent);

    [[nodiscard]] Extent2D extent() const noexcept;
    [[nodiscard]] Format format() const noexcept;
    [[nodiscard]] PresentMode presentMode() const noexcept;
    [[nodiscard]] std::uint32_t imageCount() const noexcept;
    [[nodiscard]] bool isClosed() const noexcept;

    void close() noexcept;

private:
    friend struct detail::RhiAccess;

    explicit Swapchain(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
