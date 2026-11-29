#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

#include "core/Error.h"
#include "rhi/Handles.h"
#include "rhi/Types.h"

namespace ar::rhi {

namespace detail {
struct RhiAccess;
}

struct BufferDesc {
    std::uint64_t size = 0u;
    BufferUsage usage = BufferUsage::None;
    MemoryDomain memory = MemoryDomain::DeviceLocal;
    std::string_view debugName{};
};

struct BufferView {
    BufferHandle handle{};
    std::uint64_t offset = 0u;
    std::uint64_t size = kWholeSize;
};

struct BufferInfo {
    std::uint64_t size = 0u;
    BufferUsage usage = BufferUsage::None;
    MemoryDomain memory = MemoryDomain::DeviceLocal;
    std::uint64_t deviceAddress = 0u;
    bool hostMapped = false;
};

// Owns persistent VMA-allocated buffers indexed by 8-byte generational BufferHandle.
// CpuToGpu and GpuToCpu buffers remain persistently mapped with explicit flush/invalidate helpers.
// Destruction immediately invalidates the CPU handle and defers VkBuffer/VmaAllocation release
// through Device's RetireQueue.
// Threading: device owner thread only.
class BufferStore {
public:
    struct Impl;

    explicit BufferStore(std::unique_ptr<Impl> impl) noexcept;
    ~BufferStore();

    BufferStore(const BufferStore&) = delete;
    BufferStore& operator=(const BufferStore&) = delete;

    [[nodiscard]] std::expected<BufferHandle, core::Error> create(const BufferDesc& desc);
    [[nodiscard]] std::expected<void, core::Error> destroy(BufferHandle handle);

    [[nodiscard]] bool isValid(BufferHandle handle) const noexcept;
    [[nodiscard]] std::optional<BufferInfo> info(BufferHandle handle) const noexcept;
    [[nodiscard]] std::span<std::byte> mappedSpan(BufferHandle handle) noexcept;
    [[nodiscard]] std::span<const std::byte> mappedSpan(BufferHandle handle) const noexcept;
    [[nodiscard]] std::uint64_t deviceAddress(BufferHandle handle) const noexcept;

    [[nodiscard]] std::expected<void, core::Error>
    write(BufferHandle handle, std::uint64_t offset, std::span<const std::byte> bytes);
    [[nodiscard]] std::expected<void, core::Error>
    read(BufferHandle handle, std::uint64_t offset, std::span<std::byte> outBytes) const;
    [[nodiscard]] std::expected<void, core::Error>
    flush(BufferHandle handle, std::uint64_t offset = 0u, std::uint64_t size = kWholeSize) const;
    [[nodiscard]] std::expected<void, core::Error> invalidate(
        BufferHandle handle, std::uint64_t offset = 0u, std::uint64_t size = kWholeSize) const;

    void setDebugName(BufferHandle handle, std::string_view name) const noexcept;
    [[nodiscard]] std::size_t liveCount() const noexcept;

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
