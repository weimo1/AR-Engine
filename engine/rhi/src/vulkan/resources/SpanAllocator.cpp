#include "rhi/SpanAllocator.h"

#include <algorithm>
#include <limits>
#include <utility>

namespace ar::rhi {

namespace {

core::Error spanError(core::ErrorCategory category, std::string message) {
    return core::Error{category, core::ErrorStage::Validation, std::move(message), std::nullopt};
}

constexpr bool isPowerOfTwo(std::uint64_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

std::optional<std::uint64_t> checkedAlignUp(std::uint64_t value, std::uint64_t alignment) noexcept {
    if (!isPowerOfTwo(alignment)) {
        return std::nullopt;
    }
    const std::uint64_t mask = alignment - 1u;
    if (value > (std::numeric_limits<std::uint64_t>::max)() - mask) {
        return std::nullopt;
    }
    return (value + mask) & ~mask;
}

} // namespace

SpanAllocator::SpanAllocator(std::uint64_t capacity) {
    reset(capacity);
}

void SpanAllocator::reset(std::uint64_t newCapacity) {
    m_capacity = newCapacity;
    m_usedBytes = 0u;
    m_allocated.clear();
    m_freeBlocks.clear();
    if (newCapacity > 0u) {
        m_freeBlocks.push_back(FreeBlock{0u, newCapacity});
    }
}

std::expected<BufferSpan, core::Error>
SpanAllocator::allocate(std::uint64_t size, std::uint64_t alignment) {
    if (size == 0u) {
        return std::unexpected(spanError(
            core::ErrorCategory::InvalidArguments, "SpanAllocator::allocate size must be > 0"));
    }
    if (!isPowerOfTwo(alignment)) {
        return std::unexpected(spanError(
            core::ErrorCategory::InvalidArguments,
            "SpanAllocator::allocate alignment must be a power of two"));
    }
    if (size > m_capacity - m_usedBytes) {
        return std::unexpected(
            spanError(core::ErrorCategory::OutputFailed, "SpanAllocator out of capacity"));
    }

    std::size_t bestIdx = m_freeBlocks.size();
    std::uint64_t bestAlignedOffset = 0u;
    std::uint64_t bestBlockSize = (std::numeric_limits<std::uint64_t>::max)();

    for (std::size_t i = 0u; i < m_freeBlocks.size(); ++i) {
        const FreeBlock& blk = m_freeBlocks[i];
        const auto aligned = checkedAlignUp(blk.offset, alignment);
        if (!aligned.has_value()) {
            continue;
        }
        const std::uint64_t prefix = *aligned - blk.offset;
        if (prefix > blk.size || size > blk.size - prefix) {
            continue;
        }
        if (blk.size < bestBlockSize) {
            bestIdx = i;
            bestAlignedOffset = *aligned;
            bestBlockSize = blk.size;
        }
    }

    if (bestIdx == m_freeBlocks.size()) {
        return std::unexpected(spanError(
            core::ErrorCategory::OutputFailed,
            "SpanAllocator has no contiguous free block satisfying size and alignment"));
    }

    const FreeBlock chosen = m_freeBlocks[bestIdx];
    const std::uint64_t prefix = bestAlignedOffset - chosen.offset;
    const std::uint64_t suffixOffset = bestAlignedOffset + size;
    const std::uint64_t suffixSize = (chosen.offset + chosen.size) - suffixOffset;

    if (prefix > 0u && suffixSize > 0u) {
        m_freeBlocks[bestIdx] = FreeBlock{chosen.offset, prefix};
        m_freeBlocks.insert(
            m_freeBlocks.begin() + static_cast<std::ptrdiff_t>(bestIdx + 1u),
            FreeBlock{suffixOffset, suffixSize});
    } else if (prefix > 0u) {
        m_freeBlocks[bestIdx] = FreeBlock{chosen.offset, prefix};
    } else if (suffixSize > 0u) {
        m_freeBlocks[bestIdx] = FreeBlock{suffixOffset, suffixSize};
    } else {
        m_freeBlocks.erase(m_freeBlocks.begin() + static_cast<std::ptrdiff_t>(bestIdx));
    }

    m_allocated.emplace(bestAlignedOffset, size);
    m_usedBytes += size;
    return BufferSpan{bestAlignedOffset, size};
}

std::expected<void, core::Error> SpanAllocator::free(BufferSpan span) {
    if (!span.valid()) {
        return std::unexpected(
            spanError(core::ErrorCategory::InvalidArguments, "cannot free an invalid BufferSpan"));
    }
    const auto it = m_allocated.find(span.offset);
    if (it == m_allocated.end() || it->second != span.size) {
        return std::unexpected(spanError(
            core::ErrorCategory::InvalidArguments,
            "BufferSpan is not currently allocated (double-free or size mismatch)"));
    }
    m_allocated.erase(it);
    m_usedBytes -= span.size;

    const auto pos = std::lower_bound(
        m_freeBlocks.begin(),
        m_freeBlocks.end(),
        span.offset,
        [](const FreeBlock& blk, std::uint64_t off) noexcept { return blk.offset < off; });

    const bool mergeLeft =
        (pos != m_freeBlocks.begin()) && ((pos - 1)->offset + (pos - 1)->size == span.offset);
    const bool mergeRight = (pos != m_freeBlocks.end()) && (span.offset + span.size == pos->offset);

    if (mergeLeft && mergeRight) {
        (pos - 1)->size += span.size + pos->size;
        m_freeBlocks.erase(pos);
    } else if (mergeLeft) {
        (pos - 1)->size += span.size;
    } else if (mergeRight) {
        pos->offset = span.offset;
        pos->size += span.size;
    } else {
        m_freeBlocks.insert(pos, FreeBlock{span.offset, span.size});
    }
    return {};
}

std::uint64_t SpanAllocator::largestFreeBlock() const noexcept {
    std::uint64_t best = 0u;
    for (const FreeBlock& blk : m_freeBlocks) {
        best = (std::max)(best, blk.size);
    }
    return best;
}

} // namespace ar::rhi
