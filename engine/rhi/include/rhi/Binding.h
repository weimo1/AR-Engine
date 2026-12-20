#pragma once

#include <cstdint>
#include <expected>
#include <limits>
#include <memory>
#include <optional>

#include "core/Error.h"
#include "rhi/Capabilities.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

// Pure hardware descriptor categories managed dynamically by BindingSystem.
enum class BindlessKind : std::uint8_t {
    SampledImage = 0u,
    StorageImage = 1u,
    UniformBuffer = 2u,
    StorageBuffer = 3u,
    Sampler = 4u,
};

// Shared Global Bindless Set 0 logical bindings used identically by both Vulkan 1.3
// SetBindingBackend and Vulkan 1.4 DescriptorHeapBackend (zero hardcoded business offsets).
inline constexpr std::uint32_t kBindlessSetIndex = 0u;
inline constexpr std::uint32_t kBindlessSampledImageBinding = 0u;
inline constexpr std::uint32_t kBindlessStorageImageBinding = 1u;
inline constexpr std::uint32_t kBindlessStorageBufferBinding = 2u;
inline constexpr std::uint32_t kBindlessUniformBufferBinding = 3u;
inline constexpr std::uint32_t kBindlessSamplerBinding = 4u;
inline constexpr std::uint32_t kBindlessDefaultSlot = 0u;

struct BindingInfo {
    BindlessHandle handle{};
    std::uint32_t shaderIndex = (std::numeric_limits<std::uint32_t>::max)();
    BindlessKind kind = BindlessKind::SampledImage;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return handle.valid() && shaderIndex != (std::numeric_limits<std::uint32_t>::max)();
    }

    constexpr bool operator==(const BindingInfo&) const noexcept = default;
};

struct BindingPoolLimits {
    std::uint32_t sampledImageCapacity = 1024u;
    std::uint32_t storageImageCapacity = 256u;
    std::uint32_t storageBufferCapacity = 512u;
    std::uint32_t uniformBufferCapacity = 12u;
    std::uint32_t samplerCapacity = 128u;
    std::uint32_t maxPushDataBytes = 128u;
};

// Unified dynamic Bindless descriptor manager shared across Vulkan 1.3 Descriptor Set and
// Vulkan 1.4 Descriptor Heap backends. Slot 0 of every category holds a valid built-in default
// resource. Unregistered or cascade-destroyed slots stay pinned until in-flight GPU submissions
// and active recordings finish, then reset to slot 0's default before returning to the free pool.
// Threading: device owner thread only.
class BindingSystem {
public:
    struct Impl;

    ~BindingSystem();

    BindingSystem(const BindingSystem&) = delete;
    BindingSystem& operator=(const BindingSystem&) = delete;
    BindingSystem(BindingSystem&&) = delete;
    BindingSystem& operator=(BindingSystem&&) = delete;

    [[nodiscard]] BindingBackend backend() const noexcept;
    [[nodiscard]] const BindingPoolLimits& limits() const noexcept;

    [[nodiscard]] std::expected<BindingInfo, core::Error>
    registerSampledImage(ImageViewHandle view);
    [[nodiscard]] std::expected<BindingInfo, core::Error>
    registerStorageImage(ImageViewHandle view);
    [[nodiscard]] std::expected<BindingInfo, core::Error> registerStorageBuffer(
        BufferHandle buffer, std::uint64_t offset = 0u, std::uint64_t size = kWholeSize);
    [[nodiscard]] std::expected<BindingInfo, core::Error> registerUniformBuffer(
        BufferHandle buffer, std::uint64_t offset = 0u, std::uint64_t size = kWholeSize);
    [[nodiscard]] std::expected<BindingInfo, core::Error> registerSampler(SamplerHandle sampler);

    [[nodiscard]] std::optional<std::uint32_t> resolve(BindlessHandle handle) const noexcept;
    [[nodiscard]] std::optional<BindingInfo> info(BindlessHandle handle) const noexcept;
    // Device-owner-thread reverse lookup for on-demand binding diagnostics (unused on hot path).
    [[nodiscard]] std::optional<BindingInfo>
    findActiveBySlot(BindlessKind kind, std::uint32_t shaderIndex) const noexcept;

    void unregister(BindlessHandle handle);

    [[nodiscard]] ImageHandle defaultSampledImage() const noexcept;
    [[nodiscard]] ImageViewHandle defaultSampledImageView() const noexcept;
    [[nodiscard]] ImageHandle defaultStorageImage() const noexcept;
    [[nodiscard]] ImageViewHandle defaultStorageImageView() const noexcept;
    [[nodiscard]] BufferHandle defaultBuffer() const noexcept;
    [[nodiscard]] SamplerHandle defaultSampler() const noexcept;

    [[nodiscard]] std::uint32_t activeSlotCount(BindlessKind kind) const noexcept;
    [[nodiscard]] std::uint32_t retiredPendingCount(BindlessKind kind) const noexcept;

private:
    friend struct detail::RhiAccess;

    explicit BindingSystem(std::unique_ptr<Impl> impl) noexcept;

    [[nodiscard]] Impl& impl() noexcept {
        return *m_impl;
    }
    [[nodiscard]] const Impl& impl() const noexcept {
        return *m_impl;
    }

    std::unique_ptr<Impl> m_impl;
};

} // namespace ar::rhi
