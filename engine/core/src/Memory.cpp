#include "core/Memory.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace ar::core {
namespace {

struct AtomicTagCounters {
    std::atomic<std::uint64_t> current{0u};
    std::atomic<std::uint64_t> peak{0u};
};

std::array<AtomicTagCounters, static_cast<std::size_t>(MemoryTag::Count)> g_memoryCounters{};

std::size_t tagIndex(MemoryTag tag) noexcept {
    const auto idx = static_cast<std::size_t>(tag);
    return idx < g_memoryCounters.size() ? idx : 0u;
}

std::size_t alignUpSize(std::size_t value, std::size_t alignment) noexcept {
    const std::size_t mask = alignment - 1u;
    return (value + mask) & ~mask;
}

bool isPowerOfTwoSize(std::size_t value) noexcept {
    return value != 0u && (value & (value - 1u)) == 0u;
}

} // namespace

void MemoryTracker::recordAlloc(MemoryTag tag, std::size_t bytes) noexcept {
    auto& counter = g_memoryCounters[tagIndex(tag)];
    const std::uint64_t now =
        counter.current.fetch_add(static_cast<std::uint64_t>(bytes), std::memory_order_relaxed) +
        static_cast<std::uint64_t>(bytes);
    std::uint64_t prevPeak = counter.peak.load(std::memory_order_relaxed);
    while (now > prevPeak &&
           !counter.peak.compare_exchange_weak(
               prevPeak, now, std::memory_order_relaxed, std::memory_order_relaxed)) {}
}

void MemoryTracker::recordFree(MemoryTag tag, std::size_t bytes) noexcept {
    auto& counter = g_memoryCounters[tagIndex(tag)];
    const std::uint64_t delta = static_cast<std::uint64_t>(bytes);
    std::uint64_t prev = counter.current.load(std::memory_order_relaxed);
    while (!counter.current.compare_exchange_weak(
        prev,
        prev >= delta ? (prev - delta) : 0u,
        std::memory_order_relaxed,
        std::memory_order_relaxed)) {}
}

MemoryTagSnapshot MemoryTracker::snapshot(MemoryTag tag) noexcept {
    const auto& counter = g_memoryCounters[tagIndex(tag)];
    return MemoryTagSnapshot{
        counter.current.load(std::memory_order_relaxed),
        counter.peak.load(std::memory_order_relaxed)};
}

FrameLinearArena::FrameLinearArena(std::size_t pageBytes, MemoryTag tag, std::size_t maxBytes)
    : m_pageBytes((std::max)(pageBytes, kCacheLineSize)), m_maxBytes(maxBytes), m_tag(tag) {
    const std::size_t initialPageBytes =
        m_maxBytes != 0u ? (std::min)(m_pageBytes, (std::max)(m_maxBytes, kCacheLineSize))
                         : m_pageBytes;
    m_residentPages.push_back(allocateRawPage(initialPageBytes, kCacheLineSize));
}

FrameLinearArena::~FrameLinearArena() {
    for (Page& page : m_oversizedPages) {
        freeRawPage(page);
    }
    for (Page& page : m_residentPages) {
        freeRawPage(page);
    }
    m_oversizedPages.clear();
    m_residentPages.clear();
}

FrameLinearArena::Page
FrameLinearArena::allocateRawPage(std::size_t capacity, std::size_t alignment) {
    const std::size_t effectiveAlign = (std::max)(alignment, kCacheLineSize);
    auto* raw = static_cast<std::byte*>(::operator new(capacity, std::align_val_t{effectiveAlign}));
    MemoryTracker::recordAlloc(m_tag, capacity);
    m_capacityBytes += capacity;
    return Page{raw, capacity, 0u, effectiveAlign};
}

void FrameLinearArena::freeRawPage(Page& page) noexcept {
    if (page.data == nullptr) {
        return;
    }
    ::operator delete(page.data, std::align_val_t{page.alignment});
    MemoryTracker::recordFree(m_tag, page.capacity);
    m_capacityBytes = m_capacityBytes >= page.capacity ? (m_capacityBytes - page.capacity) : 0u;
    page.data = nullptr;
    page.capacity = 0u;
    page.offset = 0u;
}

void* FrameLinearArena::tryAllocate(std::size_t bytes, std::size_t alignment) noexcept {
    m_ownerGuard.assertOwnerThread();

    const std::size_t allocBytes = bytes == 0u ? 1u : bytes;
    const std::size_t effAlign =
        isPowerOfTwoSize(alignment) ? alignment : alignof(std::max_align_t);

    if (m_maxBytes != 0u && (m_usedBytes > m_maxBytes || allocBytes > m_maxBytes - m_usedBytes)) {
        return nullptr;
    }

    try {
        if (allocBytes > m_pageBytes || effAlign > kCacheLineSize) {
            m_oversizedPages.reserve(m_oversizedPages.size() + 1u);
            Page oversized = allocateRawPage(allocBytes, effAlign);
            oversized.offset = allocBytes;
            m_usedBytes += allocBytes;
            void* ptr = oversized.data;
            m_oversizedPages.push_back(oversized);
            return ptr;
        }

        while (m_activePageIndex < m_residentPages.size()) {
            Page& page = m_residentPages[m_activePageIndex];
            const std::size_t alignedOffset = alignUpSize(page.offset, effAlign);
            if (alignedOffset >= page.offset && alignedOffset <= page.capacity &&
                allocBytes <= page.capacity - alignedOffset) {
                page.offset = alignedOffset + allocBytes;
                m_usedBytes += allocBytes;
                return page.data + alignedOffset;
            }
            ++m_activePageIndex;
        }

        m_residentPages.reserve(m_residentPages.size() + 1u);
        m_residentPages.push_back(allocateRawPage(m_pageBytes, kCacheLineSize));
        Page& fresh = m_residentPages[m_activePageIndex];
        const std::size_t alignedOffset = alignUpSize(fresh.offset, effAlign);
        fresh.offset = alignedOffset + allocBytes;
        m_usedBytes += allocBytes;
        return fresh.data + alignedOffset;
    } catch (const std::bad_alloc&) {
        return nullptr;
    }
}

void* FrameLinearArena::allocate(std::size_t bytes, std::size_t alignment) {
    void* ptr = tryAllocate(bytes, alignment);
    if (ptr == nullptr) {
        throw std::bad_alloc{};
    }
    return ptr;
}

void FrameLinearArena::reset() noexcept {
    m_ownerGuard.assertOwnerThread();

    for (Page& page : m_oversizedPages) {
#if !defined(NDEBUG)
        if (page.data != nullptr && page.offset > 0u) {
            std::memset(page.data, 0xCD, page.offset);
        }
#endif
        freeRawPage(page);
    }
    m_oversizedPages.clear();

    for (Page& page : m_residentPages) {
#if !defined(NDEBUG)
        if (page.data != nullptr && page.offset > 0u) {
            std::memset(page.data, 0xCD, page.offset);
        }
#endif
        page.offset = 0u;
    }
    m_activePageIndex = 0u;
    m_usedBytes = 0u;
    ++m_epoch;
}

} // namespace ar::core
