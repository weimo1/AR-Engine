#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory_resource>
#include <memory>
#include <new>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "core/ThreadAffinity.h"

namespace ar::core {

inline constexpr std::size_t kCacheLineSize = 64u;

enum class MemoryTag : std::uint8_t {
    CoreArena = 0u,
    JobPool,
    SceneEcs,
    AssetCpu,
    RenderWorld,
    RhiTransient,
    RhiPersistent,
    Count,
};

struct MemoryTagSnapshot {
    std::uint64_t currentBytes = 0u;
    std::uint64_t peakBytes = 0u;
};

// Lightweight atomic per-tag memory accounting (no global operator new override).
class MemoryTracker {
public:
    static void recordAlloc(MemoryTag tag, std::size_t bytes) noexcept;
    static void recordFree(MemoryTag tag, std::size_t bytes) noexcept;
    [[nodiscard]] static MemoryTagSnapshot snapshot(MemoryTag tag) noexcept;
};

// Paged per-frame linear bump allocator with O(1) reset and steady-state zero OS allocations.
// Single-thread owned (checked via ThreadOwnerGuard in Debug builds).
class FrameLinearArena {
public:
    static constexpr std::size_t kDefaultPageBytes = 256u * 1024u;

    explicit FrameLinearArena(
        std::size_t pageBytes = kDefaultPageBytes,
        MemoryTag tag = MemoryTag::CoreArena,
        std::size_t maxBytes = 0u);
    ~FrameLinearArena();

    FrameLinearArena(const FrameLinearArena&) = delete;
    FrameLinearArena& operator=(const FrameLinearArena&) = delete;
    FrameLinearArena(FrameLinearArena&&) = delete;
    FrameLinearArena& operator=(FrameLinearArena&&) = delete;

    // Non-throwing linear allocation; returns nullptr when maxBytes budget or OS memory is
    // exhausted without mutating existing allocations.
    [[nodiscard]] void*
    tryAllocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t)) noexcept;

    [[nodiscard]] void*
    allocate(std::size_t bytes, std::size_t alignment = alignof(std::max_align_t));

    template <typename T, typename... Args>
        requires std::is_trivially_destructible_v<T>
    [[nodiscard]] T* make(Args&&... args) {
        void* mem = allocate(sizeof(T), alignof(T));
        return ::new (mem) T(std::forward<Args>(args)...);
    }

    template <typename T>
        requires std::is_trivially_destructible_v<T>
    [[nodiscard]] std::span<T> allocateSpan(std::size_t count) {
        if (count == 0u) {
            return {};
        }
        if (count > (std::numeric_limits<std::size_t>::max)() / sizeof(T)) {
            throw std::bad_array_new_length();
        }
        void* mem = allocate(sizeof(T) * count, alignof(T));
        T* ptr = static_cast<T*>(mem);
        for (std::size_t i = 0u; i < count; ++i) {
            ::new (ptr + i) T();
        }
        return std::span<T>(ptr, count);
    }

    // Resets cursors to 0, frees oversized one-off pages, keeps resident pages, increments epoch.
    void reset() noexcept;

    [[nodiscard]] std::size_t usedBytes() const noexcept {
        return m_usedBytes;
    }
    [[nodiscard]] std::size_t capacityBytes() const noexcept {
        return m_capacityBytes;
    }
    [[nodiscard]] std::size_t maxBytes() const noexcept {
        return m_maxBytes;
    }
    void setMaxBytes(std::size_t maxBytes) noexcept {
        m_ownerGuard.assertOwnerThread();
        m_maxBytes = maxBytes;
    }
    [[nodiscard]] std::uint64_t epoch() const noexcept {
        return m_epoch;
    }

private:
    struct Page {
        std::byte* data = nullptr;
        std::size_t capacity = 0u;
        std::size_t offset = 0u;
        std::size_t alignment = kCacheLineSize;
    };

    Page allocateRawPage(std::size_t capacity, std::size_t alignment);
    void freeRawPage(Page& page) noexcept;

    std::size_t m_pageBytes = kDefaultPageBytes;
    std::size_t m_maxBytes = 0u;
    MemoryTag m_tag = MemoryTag::CoreArena;
    std::vector<Page> m_residentPages;
    std::vector<Page> m_oversizedPages;
    std::size_t m_activePageIndex = 0u;
    std::size_t m_usedBytes = 0u;
    std::size_t m_capacityBytes = 0u;
    std::uint64_t m_epoch = 0u;
    ThreadOwnerGuard m_ownerGuard;
};

// Adapts FrameLinearArena to std::pmr::memory_resource for std::pmr::vector<T> etc.
class ArenaMemoryResource final : public std::pmr::memory_resource {
public:
    explicit ArenaMemoryResource(FrameLinearArena& arena) noexcept : m_arena(&arena) {}

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        return m_arena->allocate(bytes, alignment);
    }

    void do_deallocate(void*, std::size_t, std::size_t) noexcept override {
        // Linear arena reclaims all allocations collectively at FrameLinearArena::reset().
    }

    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

    FrameLinearArena* m_arena = nullptr;
};

// Slab-based fixed-size object pool with intrusive free list (zero per-object heap fragmentation).
template <typename T, std::size_t SlabCount = 64u> class FixedBlockPool {
public:
    static_assert(SlabCount > 0u, "SlabCount must be positive");

    explicit FixedBlockPool(MemoryTag tag = MemoryTag::JobPool) noexcept : m_tag(tag) {}

    ~FixedBlockPool() {
        AR_ASSERT(m_liveCount == 0u, "FixedBlockPool destroyed with live objects still allocated");
        for (Slot* slab : m_slabs) {
            ::operator delete(slab, std::align_val_t{alignof(Slot)});
            MemoryTracker::recordFree(m_tag, sizeof(Slot) * SlabCount);
        }
        m_slabs.clear();
        m_freeHead = nullptr;
    }

    FixedBlockPool(const FixedBlockPool&) = delete;
    FixedBlockPool& operator=(const FixedBlockPool&) = delete;
    FixedBlockPool(FixedBlockPool&&) = delete;
    FixedBlockPool& operator=(FixedBlockPool&&) = delete;

    template <typename... Args> [[nodiscard]] T* allocate(Args&&... args) {
        if (m_freeHead == nullptr) {
            growSlab();
        }
        Slot* slot = m_freeHead;
        m_freeHead = slot->nextFree;
        T* obj = nullptr;
        try {
            obj = ::new (static_cast<void*>(slot->storage)) T(std::forward<Args>(args)...);
        } catch (...) {
            slot->nextFree = m_freeHead;
            m_freeHead = slot;
            throw;
        }
        ++m_liveCount;
        return obj;
    }

    void deallocate(T* ptr) noexcept {
        if (ptr == nullptr) {
            return;
        }
        ptr->~T();
        auto* slot = reinterpret_cast<Slot*>(ptr);
        slot->nextFree = m_freeHead;
        m_freeHead = slot;
        --m_liveCount;
    }

    [[nodiscard]] std::size_t liveCount() const noexcept {
        return m_liveCount;
    }
    [[nodiscard]] std::size_t capacity() const noexcept {
        return m_slabs.size() * SlabCount;
    }

private:
    union Slot {
        alignas(T) std::byte storage[sizeof(T)];
        Slot* nextFree;
    };

    void growSlab() {
        const auto releaseSlab = [](Slot* ptr) noexcept {
            ::operator delete(ptr, std::align_val_t{alignof(Slot)});
        };
        std::unique_ptr<Slot, decltype(releaseSlab)> owner(
            static_cast<Slot*>(
                ::operator new(sizeof(Slot) * SlabCount, std::align_val_t{alignof(Slot)})),
            releaseSlab);
        m_slabs.push_back(owner.get());
        MemoryTracker::recordAlloc(m_tag, sizeof(Slot) * SlabCount);
        Slot* slab = owner.release();
        for (std::size_t i = 0u; i + 1u < SlabCount; ++i) {
            slab[i].nextFree = &slab[i + 1u];
        }
        slab[SlabCount - 1u].nextFree = m_freeHead;
        m_freeHead = &slab[0u];
    }

    MemoryTag m_tag = MemoryTag::JobPool;
    std::vector<Slot*> m_slabs;
    Slot* m_freeHead = nullptr;
    std::size_t m_liveCount = 0u;
};

} // namespace ar::core
