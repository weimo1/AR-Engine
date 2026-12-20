#pragma once

#include <atomic>
#include <algorithm>
#include <type_traits>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "core/Handle.h"

namespace ar::core {

namespace detail {

inline constexpr std::uint32_t kSlotLocalGenerationMask = 0x000FFFFFu;

[[nodiscard]] inline std::uint32_t nextPoolGenerationBase() noexcept {
    static std::atomic<std::uint32_t> s_poolCounter{0u};
    const std::uint32_t id = (s_poolCounter.fetch_add(1u, std::memory_order_relaxed) % 0xFFFu) + 1u;
    // Place pool salt in upper 12 bits of the 32-bit generation; leaves >1M generations per slot.
    return (id << 20u) | 1u;
}

} // namespace detail

// O(1) generational slot table for handle-indexed resource stores (rhi::BufferStore, ImageStore,
// etc.). Single-owner / non-thread-safe by default; outer owner enforces synchronization contract.
// Borrowed pointers may be invalidated by create/clear; handles remain the stable identity.
template <typename T, HandleTag Tag> class SlotPool {
public:
    using HandleType = Handle<Tag>;

    SlotPool() noexcept : m_initialGeneration(detail::nextPoolGenerationBase()) {}

    template <typename... Args> [[nodiscard]] HandleType create(Args&&... args) {
        static_assert(
            std::is_nothrow_move_constructible_v<T> || std::is_copy_constructible_v<T>,
            "SlotPool growth requires nonthrowing move construction or copy construction");
        const bool reused = m_freeHead != kInvalidFreeIndex;
        std::uint32_t slotIndex = m_freeHead;
        if (!reused) {
            if (m_slots.size() >= HandleType::kMaxIndex) {
                return HandleType{};
            }
            slotIndex = static_cast<std::uint32_t>(m_slots.size());
            Slot slot{};
            slot.generation = m_initialGeneration;
            m_slots.push_back(std::move(slot));
        }
        try {
            m_slots[slotIndex].value.emplace(std::forward<Args>(args)...);
        } catch (...) {
            if (!reused) {
                m_slots.pop_back();
            }
            throw;
        }
        Slot& slot = m_slots[slotIndex];
        if (reused) {
            m_freeHead = slot.nextFree;
        }
        slot.nextFree = kInvalidFreeIndex;
        ++m_liveCount;
        return HandleType::make(slotIndex + 1u, slot.generation);
    }

    [[nodiscard]] T* tryGet(HandleType handle) noexcept {
        if (!handle.valid() || handle.tag() != static_cast<std::uint8_t>(Tag::kTagId)) {
            return nullptr;
        }
        const std::uint32_t slotIndex = handle.index() - 1u;
        if (slotIndex >= m_slots.size()) {
            return nullptr;
        }
        Slot& slot = m_slots[slotIndex];
        if (!slot.value.has_value() || slot.generation != handle.generation()) {
            return nullptr;
        }
        return &(*slot.value);
    }

    [[nodiscard]] const T* tryGet(HandleType handle) const noexcept {
        if (!handle.valid() || handle.tag() != static_cast<std::uint8_t>(Tag::kTagId)) {
            return nullptr;
        }
        const std::uint32_t slotIndex = handle.index() - 1u;
        if (slotIndex >= m_slots.size()) {
            return nullptr;
        }
        const Slot& slot = m_slots[slotIndex];
        if (!slot.value.has_value() || slot.generation != handle.generation()) {
            return nullptr;
        }
        return &(*slot.value);
    }

    bool destroy(HandleType handle) noexcept {
        if (!handle.valid() || handle.tag() != static_cast<std::uint8_t>(Tag::kTagId)) {
            return false;
        }
        const std::uint32_t slotIndex = handle.index() - 1u;
        if (slotIndex >= m_slots.size()) {
            return false;
        }
        Slot& slot = m_slots[slotIndex];
        if (!slot.value.has_value() || slot.generation != handle.generation()) {
            return false;
        }
        slot.value.reset();
        --m_liveCount;

        // Permanently retire slot before its local generation counter wraps into another pool's
        // salt.
        if ((slot.generation & detail::kSlotLocalGenerationMask) <
            detail::kSlotLocalGenerationMask) {
            ++slot.generation;
            slot.nextFree = m_freeHead;
            m_freeHead = slotIndex;
        } else {
            slot.generation = 0u;
        }
        return true;
    }

    template <typename Fn> void forEach(Fn&& fn) {
        for (std::uint32_t i = 0u; i < m_slots.size(); ++i) {
            if (m_slots[i].value.has_value()) {
                fn(HandleType::make(i + 1u, m_slots[i].generation), *m_slots[i].value);
            }
        }
    }

    template <typename Fn> void forEach(Fn&& fn) const {
        for (std::uint32_t i = 0u; i < m_slots.size(); ++i) {
            if (m_slots[i].value.has_value()) {
                fn(HandleType::make(i + 1u, m_slots[i].generation), *m_slots[i].value);
            }
        }
    }

    void clear() noexcept {
        m_freeHead = kInvalidFreeIndex;
        m_liveCount = 0u;
        // Preserve per-slot generation history across clear() so no pre-clear handle can ever
        // ABA-collide even after >4095 clears; exhausted slots stay permanently retired.
        for (std::size_t idx = m_slots.size(); idx > 0u; --idx) {
            const std::uint32_t i = static_cast<std::uint32_t>(idx - 1u);
            Slot& slot = m_slots[i];
            if (slot.value.has_value()) {
                slot.value.reset();
                if ((slot.generation & detail::kSlotLocalGenerationMask) <
                    detail::kSlotLocalGenerationMask) {
                    ++slot.generation;
                } else {
                    slot.generation = 0u;
                }
            }
            if (slot.generation != 0u) {
                slot.nextFree = m_freeHead;
                m_freeHead = i;
            } else {
                slot.nextFree = kInvalidFreeIndex;
            }
        }
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return m_liveCount;
    }
    [[nodiscard]] std::size_t capacity() const noexcept {
        return m_slots.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return m_liveCount == 0u;
    }

private:
    static constexpr std::uint32_t kInvalidFreeIndex = (std::numeric_limits<std::uint32_t>::max)();

    struct Slot {
        std::optional<T> value;
        std::uint32_t generation = 0u;
        std::uint32_t nextFree = kInvalidFreeIndex;
    };

    std::uint32_t m_initialGeneration = 1u;
    std::vector<Slot> m_slots;
    std::uint32_t m_freeHead = kInvalidFreeIndex;
    std::size_t m_liveCount = 0u;
};

// Contiguous swap-and-pop slot map preserving O(1) stable handles alongside cache-friendly spans.
// Growth can invalidate borrowed values/spans. Destroy can move the last value into the erased
// slot. Nonthrowing move assignment is required by destroy's noexcept contract.
template <typename T, HandleTag Tag> class DenseSlotMap {
public:
    using HandleType = Handle<Tag>;

    DenseSlotMap() noexcept : m_initialGeneration(detail::nextPoolGenerationBase()) {}

    template <typename... Args> [[nodiscard]] HandleType create(Args&&... args) {
        static_assert(
            std::is_nothrow_move_constructible_v<T> || std::is_copy_constructible_v<T>,
            "DenseSlotMap growth requires nonthrowing move construction or copy construction");
        const bool reused = m_freeHead != kInvalidIndex;
        std::uint32_t sparseIndex = m_freeHead;
        if (!reused) {
            if (m_sparse.size() >= HandleType::kMaxIndex) {
                return HandleType{};
            }
            sparseIndex = static_cast<std::uint32_t>(m_sparse.size());
            SparseSlot entry{};
            entry.generation = m_initialGeneration;
            m_sparse.push_back(entry);
        }
        const std::uint32_t denseIdx = static_cast<std::uint32_t>(m_denseValues.size());
        const HandleType handle =
            HandleType::make(sparseIndex + 1u, m_sparse[sparseIndex].generation);
        try {
            // Secure the second vector's capacity before constructing the value. Handle copies
            // cannot throw, so publication after value construction has no allocation point.
            if (m_denseHandles.size() == m_denseHandles.capacity()) {
                m_denseHandles.reserve((std::max)(std::size_t{1u}, m_denseHandles.capacity() * 2u));
            }
            m_denseValues.emplace_back(std::forward<Args>(args)...);
        } catch (...) {
            if (!reused) {
                m_sparse.pop_back();
            }
            throw;
        }
        m_denseHandles.push_back(handle);
        if (reused) {
            m_freeHead = m_sparse[sparseIndex].nextFree;
        }
        m_sparse[sparseIndex].nextFree = kInvalidIndex;
        m_sparse[sparseIndex].denseIndex = denseIdx;
        m_sparse[sparseIndex].alive = true;
        return handle;
    }

    [[nodiscard]] std::optional<std::size_t> indexOf(HandleType handle) const noexcept {
        if (!handle.valid() || handle.tag() != static_cast<std::uint8_t>(Tag::kTagId)) {
            return std::nullopt;
        }
        const std::uint32_t sparseIndex = handle.index() - 1u;
        if (sparseIndex >= m_sparse.size()) {
            return std::nullopt;
        }
        const SparseSlot& entry = m_sparse[sparseIndex];
        if (!entry.alive || entry.generation != handle.generation()) {
            return std::nullopt;
        }
        return static_cast<std::size_t>(entry.denseIndex);
    }

    [[nodiscard]] T* tryGet(HandleType handle) noexcept {
        const auto idx = indexOf(handle);
        return idx.has_value() ? &m_denseValues[*idx] : nullptr;
    }

    [[nodiscard]] const T* tryGet(HandleType handle) const noexcept {
        const auto idx = indexOf(handle);
        return idx.has_value() ? &m_denseValues[*idx] : nullptr;
    }

    bool destroy(HandleType handle) noexcept {
        static_assert(
            std::is_nothrow_move_assignable_v<T>,
            "DenseSlotMap swap-and-pop requires nonthrowing move assignment");
        const auto idxOpt = indexOf(handle);
        if (!idxOpt.has_value()) {
            return false;
        }
        const std::size_t denseIdx = *idxOpt;
        const std::size_t lastIdx = m_denseValues.size() - 1u;
        const std::uint32_t removedSparse = handle.index() - 1u;

        if (denseIdx != lastIdx) {
            m_denseValues[denseIdx] = std::move(m_denseValues[lastIdx]);
            const HandleType movedHandle = m_denseHandles[lastIdx];
            m_denseHandles[denseIdx] = movedHandle;
            m_sparse[movedHandle.index() - 1u].denseIndex = static_cast<std::uint32_t>(denseIdx);
        }

        m_denseValues.pop_back();
        m_denseHandles.pop_back();

        SparseSlot& entry = m_sparse[removedSparse];
        entry.alive = false;
        entry.denseIndex = kInvalidIndex;
        if ((entry.generation & detail::kSlotLocalGenerationMask) <
            detail::kSlotLocalGenerationMask) {
            ++entry.generation;
            entry.nextFree = m_freeHead;
            m_freeHead = removedSparse;
        } else {
            entry.generation = 0u;
        }
        return true;
    }

    void clear() noexcept {
        m_denseValues.clear();
        m_denseHandles.clear();
        m_freeHead = kInvalidIndex;
        // Preserve per-slot generation history across clear() so no pre-clear handle can ever
        // ABA-collide even after >4095 clears; exhausted slots stay permanently retired.
        for (std::size_t idx = m_sparse.size(); idx > 0u; --idx) {
            const std::uint32_t i = static_cast<std::uint32_t>(idx - 1u);
            SparseSlot& entry = m_sparse[i];
            if (entry.alive) {
                entry.alive = false;
                entry.denseIndex = kInvalidIndex;
                if ((entry.generation & detail::kSlotLocalGenerationMask) <
                    detail::kSlotLocalGenerationMask) {
                    ++entry.generation;
                } else {
                    entry.generation = 0u;
                }
            }
            if (entry.generation != 0u) {
                entry.nextFree = m_freeHead;
                m_freeHead = i;
            } else {
                entry.nextFree = kInvalidIndex;
            }
        }
    }

    [[nodiscard]] std::span<T> values() noexcept {
        return m_denseValues;
    }
    [[nodiscard]] std::span<const T> values() const noexcept {
        return m_denseValues;
    }
    [[nodiscard]] std::span<const HandleType> handles() const noexcept {
        return m_denseHandles;
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return m_denseValues.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return m_denseValues.empty();
    }

private:
    static constexpr std::uint32_t kInvalidIndex = (std::numeric_limits<std::uint32_t>::max)();

    struct SparseSlot {
        std::uint32_t denseIndex = kInvalidIndex;
        std::uint32_t generation = 0u;
        std::uint32_t nextFree = kInvalidIndex;
        bool alive = false;
    };

    std::uint32_t m_initialGeneration = 1u;
    std::vector<SparseSlot> m_sparse;
    std::vector<T> m_denseValues;
    std::vector<HandleType> m_denseHandles;
    std::uint32_t m_freeHead = kInvalidIndex;
};

} // namespace ar::core
