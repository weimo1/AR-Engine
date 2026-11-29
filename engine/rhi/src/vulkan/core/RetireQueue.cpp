#include <algorithm>
#include <utility>
#include <vector>

#include "core/Assert.h"
#include "rhi/Queue.h"

namespace ar::rhi {

RetireRecordId RetireQueue::makeId(std::uint32_t index, std::uint32_t gen) noexcept {
    return (static_cast<std::uint64_t>(index + 1u) << 32u) | static_cast<std::uint64_t>(gen);
}

std::uint32_t RetireQueue::idIndex(RetireRecordId id) noexcept {
    return static_cast<std::uint32_t>(id >> 32u) - 1u;
}

std::uint32_t RetireQueue::idGeneration(RetireRecordId id) noexcept {
    return static_cast<std::uint32_t>(id & 0xFFFFFFFFull);
}

RetireQueue::Record* RetireQueue::findRecord(RetireRecordId id) noexcept {
    if (id == kInvalidRetireRecordId || (id >> 32u) == 0u) {
        return nullptr;
    }
    const std::uint32_t index = idIndex(id);
    if (index >= m_records.size()) {
        return nullptr;
    }
    Record& rec = m_records[index];
    if (!rec.occupied || rec.generation != idGeneration(id)) {
        return nullptr;
    }
    return &rec;
}

const RetireQueue::Record* RetireQueue::findRecord(RetireRecordId id) const noexcept {
    if (id == kInvalidRetireRecordId || (id >> 32u) == 0u) {
        return nullptr;
    }
    const std::uint32_t index = idIndex(id);
    if (index >= m_records.size()) {
        return nullptr;
    }
    const Record& rec = m_records[index];
    if (!rec.occupied || rec.generation != idGeneration(id)) {
        return nullptr;
    }
    return &rec;
}

RetireRecordId
RetireQueue::track(RetireResourceKind kind, std::move_only_function<void()> destroyFn) {
    m_ownerThread.assertOwnerThread();
    std::uint32_t index = 0u;
    if (!m_freeList.empty()) {
        index = m_freeList.back();
        m_freeList.pop_back();
    } else {
        index = static_cast<std::uint32_t>(m_records.size());
        m_records.emplace_back();
        m_records[index].generation = 1u;
    }

    Record& rec = m_records[index];
    AR_ASSERT(!rec.occupied, "RetireQueue reused an occupied slot");
    if (rec.generation == 0u) {
        rec.generation = 1u;
    }
    rec.occupied = true;
    rec.retired = false;
    rec.kind = kind;
    rec.recordingBorrows = 0u;
    rec.lastUsed = {};
    rec.destroyFn = std::move(destroyFn);
    ++m_trackedCount;
    return makeId(index, rec.generation);
}

void RetireQueue::pinForRecording(RetireRecordId id) noexcept {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    AR_ASSERT(rec != nullptr, "pinForRecording called on unknown RetireRecordId");
    if (rec != nullptr) {
        ++rec->recordingBorrows;
    }
}

void RetireQueue::unpinAndRecordUse(RetireRecordId id, SyncPoint usePoint) noexcept {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    AR_ASSERT(rec != nullptr, "unpinAndRecordUse called on unknown RetireRecordId");
    if (rec != nullptr) {
        AR_ASSERT(rec->recordingBorrows > 0u, "unpinAndRecordUse underflow");
        if (rec->recordingBorrows > 0u) {
            --rec->recordingBorrows;
        }
        rec->lastUsed.record(usePoint);
    }
}

void RetireQueue::unpinWithoutSubmit(RetireRecordId id) noexcept {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    AR_ASSERT(rec != nullptr, "unpinWithoutSubmit called on unknown RetireRecordId");
    if (rec != nullptr) {
        AR_ASSERT(rec->recordingBorrows > 0u, "unpinWithoutSubmit underflow");
        if (rec->recordingBorrows > 0u) {
            --rec->recordingBorrows;
        }
    }
}

void RetireQueue::recordUse(RetireRecordId id, SyncPoint usePoint) noexcept {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    if (rec != nullptr) {
        rec->lastUsed.record(usePoint);
    }
}

void RetireQueue::recordUseSet(RetireRecordId id, const SyncPointSet& points) noexcept {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    if (rec != nullptr) {
        rec->lastUsed.merge(points);
    }
}

void RetireQueue::retire(RetireRecordId id) {
    m_ownerThread.assertOwnerThread();
    Record* rec = findRecord(id);
    if (rec == nullptr || rec->retired) {
        return;
    }
    rec->retired = true;
    ++m_retiredCount;
}

std::size_t
RetireQueue::reclaim(std::span<const std::uint64_t, kMaxPhysicalQueues> completedValues) {
    m_ownerThread.assertOwnerThread();
    struct PendingDestroy {
        RetireResourceKind kind;
        std::move_only_function<void()> fn;
    };

    std::vector<PendingDestroy> ready;
    for (std::uint32_t i = 0u; i < m_records.size(); ++i) {
        Record& rec = m_records[i];
        if (!rec.occupied || !rec.retired || rec.recordingBorrows != 0u) {
            continue;
        }
        if (!rec.lastUsed.isSatisfiedBy(completedValues)) {
            continue;
        }
        ready.push_back(PendingDestroy{rec.kind, std::move(rec.destroyFn)});
        rec.occupied = false;
        rec.retired = false;
        rec.recordingBorrows = 0u;
        rec.lastUsed = {};
        rec.generation = (rec.generation == UINT32_MAX) ? 1u : (rec.generation + 1u);
        m_freeList.push_back(i);
        --m_trackedCount;
        --m_retiredCount;
    }

    std::stable_sort(
        ready.begin(),
        ready.end(),
        [](const PendingDestroy& lhs, const PendingDestroy& rhs) noexcept {
            return static_cast<std::uint8_t>(lhs.kind) < static_cast<std::uint8_t>(rhs.kind);
        });

    for (auto& item : ready) {
        if (item.fn) {
            item.fn();
        }
    }
    return ready.size();
}

std::size_t RetireQueue::reclaimAllForShutdown() {
    m_ownerThread.assertOwnerThread();
    struct PendingDestroy {
        RetireResourceKind kind;
        std::move_only_function<void()> fn;
    };

    std::vector<PendingDestroy> all;
    all.reserve(m_trackedCount);
    for (std::uint32_t i = 0u; i < m_records.size(); ++i) {
        Record& rec = m_records[i];
        if (!rec.occupied) {
            continue;
        }
        AR_ASSERT(
            rec.recordingBorrows == 0u,
            "RetireQueue::reclaimAllForShutdown called while command recordings hold borrows");
        all.push_back(PendingDestroy{rec.kind, std::move(rec.destroyFn)});
        rec.occupied = false;
        rec.retired = false;
        rec.recordingBorrows = 0u;
        rec.lastUsed = {};
        rec.generation = (rec.generation == UINT32_MAX) ? 1u : (rec.generation + 1u);
        m_freeList.push_back(i);
    }
    m_trackedCount = 0u;
    m_retiredCount = 0u;

    std::stable_sort(
        all.begin(), all.end(), [](const PendingDestroy& lhs, const PendingDestroy& rhs) noexcept {
            return static_cast<std::uint8_t>(lhs.kind) < static_cast<std::uint8_t>(rhs.kind);
        });

    for (auto& item : all) {
        if (item.fn) {
            item.fn();
        }
    }
    return all.size();
}

void RetireQueue::abandonAll() noexcept {
    m_ownerThread.assertOwnerThread();
    m_records.clear();
    m_freeList.clear();
    m_trackedCount = 0u;
    m_retiredCount = 0u;
}

bool RetireQueue::isTracked(RetireRecordId id) const noexcept {
    return findRecord(id) != nullptr;
}

bool RetireQueue::isRetired(RetireRecordId id) const noexcept {
    const Record* rec = findRecord(id);
    return rec != nullptr && rec->retired;
}

std::uint32_t RetireQueue::recordingBorrowCount(RetireRecordId id) const noexcept {
    const Record* rec = findRecord(id);
    return rec != nullptr ? rec->recordingBorrows : 0u;
}

SyncPointSet RetireQueue::lastUsed(RetireRecordId id) const noexcept {
    const Record* rec = findRecord(id);
    return rec != nullptr ? rec->lastUsed : SyncPointSet{};
}

} // namespace ar::rhi
