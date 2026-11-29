#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <unordered_map>
#include <vector>

#include "core/Error.h"

namespace ar::rhi {

struct BufferSpan {
    std::uint64_t offset = 0u;
    std::uint64_t size = 0u;

    [[nodiscard]] constexpr bool valid() const noexcept {
        return size != 0u;
    }
    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return valid();
    }

    constexpr bool operator==(const BufferSpan&) const noexcept = default;
};

// Pure CPU coalescing free-list sub-allocator for GPU Mega-Buffers (vertex/index/instance pools),
// decoupled from physical VkBuffer ownership.
// Threading: non-thread-safe; synchronized externally by its owning pool.
class SpanAllocator {
public:
    explicit SpanAllocator(std::uint64_t capacity = 0u);

    void reset(std::uint64_t newCapacity);

    [[nodiscard]] std::expected<BufferSpan, core::Error>
    allocate(std::uint64_t size, std::uint64_t alignment = 16u);
    [[nodiscard]] std::expected<void, core::Error> free(BufferSpan span);

    [[nodiscard]] std::uint64_t capacity() const noexcept {
        return m_capacity;
    }
    [[nodiscard]] std::uint64_t usedBytes() const noexcept {
        return m_usedBytes;
    }
    [[nodiscard]] std::uint64_t freeBytes() const noexcept {
        return m_capacity - m_usedBytes;
    }
    [[nodiscard]] std::size_t freeBlockCount() const noexcept {
        return m_freeBlocks.size();
    }
    [[nodiscard]] std::uint64_t largestFreeBlock() const noexcept;
    [[nodiscard]] std::size_t allocationCount() const noexcept {
        return m_allocated.size();
    }

private:
    struct FreeBlock {
        std::uint64_t offset = 0u;
        std::uint64_t size = 0u;
    };

    std::uint64_t m_capacity = 0u;
    std::uint64_t m_usedBytes = 0u;
    std::vector<FreeBlock> m_freeBlocks;
    std::unordered_map<std::uint64_t, std::uint64_t> m_allocated;
};

} // namespace ar::rhi
