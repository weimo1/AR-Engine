#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <memory>

#include <volk.h>

#include "core/Error.h"
#include "rhi/Pipeline.h"
#include "vulkan/core/VulkanDevice.h"

namespace ar::rhi::detail {

// 56-byte binary header protecting persistent VkPipelineCache blobs against driver upgrades,
// GPU swaps, BindingBackend mismatches, truncation, and bit corruption.
struct DriverCacheHeader {
    std::array<char, 4> magic{'A', 'R', 'P', 'C'};
    std::uint32_t schemaVersion = 1u;
    std::uint32_t bindingBackend = 0u;
    std::uint32_t vendorId = 0u;
    std::uint32_t deviceId = 0u;
    std::uint32_t driverVersion = 0u;
    std::array<std::uint8_t, 16> pipelineCacheUuid{};
    std::uint64_t payloadSize = 0u;
    std::uint64_t payloadHash64 = 0u;
};

static_assert(sizeof(DriverCacheHeader) == 56u, "DriverCacheHeader must be exactly 56 bytes");

inline constexpr const char* kDriverPipelineCacheFilename = "ar_pso_cache_v1.bin";

// Owns one VkPipelineCache for the lifetime of Device.
// - Loads and strictly validates the 56-byte header on startup; any corruption or hardware/driver/
//   backend mismatch falls back cleanly to an empty VkPipelineCache with a single warning
//   diagnostic.
// - Atomically persists updated driver cache bytes ONLY during normal Device::close() (never during
//   steady-state rendering and never after VK_ERROR_DEVICE_LOST).
class DriverPipelineCache {
public:
    ~DriverPipelineCache();

    DriverPipelineCache(const DriverPipelineCache&) = delete;
    DriverPipelineCache& operator=(const DriverPipelineCache&) = delete;

    [[nodiscard]] static std::expected<std::unique_ptr<DriverPipelineCache>, core::Error>
    create(const VulkanDevice& vulkan, const std::filesystem::path& cacheDirectory);

    void saveAndDestroy(bool deviceLost) noexcept;

    [[nodiscard]] VkPipelineCache vkCache() const noexcept {
        return m_cache;
    }
    [[nodiscard]] const DriverCacheStatus& status() const noexcept {
        return m_status;
    }
    [[nodiscard]] const std::filesystem::path& filePath() const noexcept {
        return m_filePath;
    }

private:
    explicit DriverPipelineCache(const VulkanDevice& vulkan) noexcept : m_vulkan(&vulkan) {}

    const VulkanDevice* m_vulkan = nullptr;
    VkPipelineCache m_cache = VK_NULL_HANDLE;
    std::filesystem::path m_filePath;
    DriverCacheStatus m_status{};
    bool m_closed = false;
};

} // namespace ar::rhi::detail
