#include "frame/OcclusionHistoryStore.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <span>
#include <utility>

#include "HzbOcclusionGpu.h"
#include "rhi/Device.h"

namespace ar::render {
namespace {

[[nodiscard]] bool mat4NearlyEqual(const glm::mat4& a, const glm::mat4& b) noexcept {
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            if (!std::isfinite(a[c][r]) || !std::isfinite(b[c][r]) ||
                std::abs(a[c][r] - b[c][r]) > 1e-6F) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] bool vec3NearlyEqual(const glm::vec3& a, const glm::vec3& b) noexcept {
    return std::abs(a.x - b.x) <= 1e-6F && std::abs(a.y - b.y) <= 1e-6F &&
           std::abs(a.z - b.z) <= 1e-6F;
}

[[nodiscard]] std::uint64_t hashMixU32(std::uint64_t h, std::uint32_t v) noexcept {
    h ^= static_cast<std::uint64_t>(v);
    h *= 1099511628211ull;
    return h;
}

[[nodiscard]] std::uint64_t
computeMaterialOcclusionFingerprint(const gpu::MaterialGpu& mat) noexcept {
    // Captures every material property that affects depth prepass cutout, face visibility, or
    // identity.
    std::uint64_t h = 14695981039346656037ull;
    h = hashMixU32(h, mat.flagsAndMeta.x); // double-sided & material flags
    h = hashMixU32(h, mat.flagsAndMeta.y); // alphaMode (Opaque / Mask / Blend)
    h = hashMixU32(h, mat.flagsAndMeta.z); // materialId
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.metallicRoughnessAoCutoff.w)); // alphaCutoff
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.baseColorFactor.w));           // base alpha
    h = hashMixU32(h, mat.textureSlots0.x); // baseColor tex
    h = hashMixU32(h, mat.textureSlots1.y); // sampler slot
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.uvScaleOffset.x));
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.uvScaleOffset.y));
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.uvScaleOffset.z));
    h = hashMixU32(h, std::bit_cast<std::uint32_t>(mat.uvScaleOffset.w));
    return h;
}

[[nodiscard]] core::Error makeError(core::ErrorCategory cat, std::string msg) {
    return core::Error{cat, core::ErrorStage::Validation, std::move(msg), std::nullopt};
}

} // namespace

OcclusionHistoryStore::OcclusionHistoryStore(rhi::Device& device) noexcept : m_device(device) {}

OcclusionHistoryStore::~OcclusionHistoryStore() {
    releaseAll();
}

bool OcclusionHistoryStore::FlatRecordTable::resetFor(std::uint32_t expectedCount) {
    entries.clear();
    if (expectedCount == 0u) {
        if (!buckets.empty()) {
            std::fill(buckets.begin(), buckets.end(), 0u);
        }
        return false;
    }
    bool grew = false;
    if (entries.capacity() < expectedCount) {
        entries.reserve(expectedCount);
        grew = true;
    }
    std::size_t targetBuckets = 8u;
    const std::size_t minBuckets = static_cast<std::size_t>(expectedCount) * 2u;
    while (targetBuckets < minBuckets) {
        targetBuckets <<= 1u;
    }
    if (buckets.size() < targetBuckets) {
        buckets.assign(targetBuckets, 0u);
        grew = true;
    } else {
        std::fill(buckets.begin(), buckets.end(), 0u);
    }
    return grew;
}

const OcclusionHistoryStore::PrevInstanceRecord*
OcclusionHistoryStore::FlatRecordTable::find(std::uint64_t objectId) const noexcept {
    if (entries.empty() || buckets.empty()) {
        return nullptr;
    }
    const std::size_t mask = buckets.size() - 1u;
    std::size_t slot = static_cast<std::size_t>(hashObjectId(objectId)) & mask;
    while (true) {
        const std::uint32_t encoded = buckets[slot];
        if (encoded == 0u) {
            return nullptr;
        }
        const Entry& entry = entries[encoded - 1u];
        if (entry.objectId == objectId) {
            return &entry.record;
        }
        slot = (slot + 1u) & mask;
    }
}

void OcclusionHistoryStore::FlatRecordTable::insertOrMarkDuplicate(
    std::uint64_t objectId, const PrevInstanceRecord& rec) {
    const std::size_t mask = buckets.size() - 1u;
    std::size_t slot = static_cast<std::size_t>(hashObjectId(objectId)) & mask;
    while (true) {
        const std::uint32_t encoded = buckets[slot];
        if (encoded == 0u) {
            entries.push_back(Entry{.objectId = objectId, .record = rec});
            buckets[slot] = static_cast<std::uint32_t>(entries.size());
            return;
        }
        Entry& existing = entries[encoded - 1u];
        if (existing.objectId == objectId) {
            // Duplicate objectId in one frame: force conservative Main matching on next frame.
            existing.record.prevIndex = gpu::kTwoPassForceMainSlot;
            return;
        }
        slot = (slot + 1u) & mask;
    }
}

void OcclusionHistoryStore::retireViewResources(ViewState& state) noexcept {
    for (auto& v : state.visBuffers) {
        if (v.buffer.valid()) {
            static_cast<void>(m_device.buffers().destroy(v.buffer));
            v = {};
        }
    }
    for (auto& m : state.slotMapBuffers) {
        if (m.buffer.valid()) {
            static_cast<void>(m_device.buffers().destroy(m.buffer));
            m = {};
        }
    }
}

void OcclusionHistoryStore::discardCandidate(ViewState& state) noexcept {
    PendingCandidate& cand = state.pending;
    if (cand.newlyAllocatedVisBuffer.valid()) {
        static_cast<void>(m_device.buffers().destroy(cand.newlyAllocatedVisBuffer));
    }
    if (cand.newlyAllocatedMapBuffer.valid()) {
        static_cast<void>(m_device.buffers().destroy(cand.newlyAllocatedMapBuffer));
    }
    state.stagingRecords.clearKeepCapacity();
    cand = {};
}

void OcclusionHistoryStore::finalizeDeferredDestroy(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    retireViewResources(it->second);
    m_views.erase(it);
}

std::expected<bool, core::Error> OcclusionHistoryStore::stageViewDisabled(ViewHistoryKey key) {
    if (!key.valid()) {
        return false;
    }
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return false;
    }
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            "OcclusionHistoryStore duplicate registration for same ViewHistoryKey in one frame"));
    }
    bool hasAny = state.published.hasValidHistory;
    for (const auto& v : state.visBuffers) {
        hasAny = hasAny || v.buffer.valid();
    }
    if (!hasAny) {
        return false;
    }
    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    state.pending = {};
    state.pending.active = true;
    state.pending.disableOnly = true;
    m_pendingKeys.push_back(key);
    return true;
}

std::expected<OcclusionHistoryLease, core::Error>
OcclusionHistoryStore::beginView(const OcclusionHistoryBeginRequest& request) {
    const std::uint32_t instanceCount =
        request.gpuInstanceCount > 0u ? request.gpuInstanceCount
                                      : static_cast<std::uint32_t>(request.currentInstances.size());
    const bool hasCpuMetadata =
        !request.currentInstances.empty() || !request.currentObjectIds.empty();
    if (hasCpuMetadata && (request.currentInstances.size() != instanceCount ||
                           request.currentObjectIds.size() != instanceCount)) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidArguments,
            "OcclusionHistoryStore CPU instance/objectId metadata count mismatches GPU "
            "instanceCount"));
    }
    const std::uint32_t neededCap = (std::max)(1u, instanceCount);

    // Temporary views (invalid key) do not participate in cross-frame occlusion history.
    if (!request.key.valid()) {
        return OcclusionHistoryLease{};
    }

    auto [it, inserted] = m_views.try_emplace(request.key);
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(makeError(
            core::ErrorCategory::InvalidState,
            "OcclusionHistoryStore duplicate beginView for same ViewHistoryKey in one frame"));
    }

    rhi::BufferHandle newlyAllocatedMap{};
    std::uint32_t newlyAllocatedMapCap = 0u;
    rhi::BufferHandle retiredMap{};
    rhi::BufferHandle newlyAllocatedVis{};
    std::uint32_t newlyAllocatedVisCap = 0u;
    rhi::BufferHandle retiredVis{};
    bool cleanupArmed = true;
    struct AllocCleanupGuard {
        OcclusionHistoryStore* self = nullptr;
        decltype(m_views)::iterator viewIt{};
        bool insertedEntry = false;
        bool* armed = nullptr;
        rhi::BufferHandle* mapBuf = nullptr;
        rhi::BufferHandle* visBuf = nullptr;
        ~AllocCleanupGuard() {
            if (armed != nullptr && *armed && self != nullptr) {
                if (visBuf != nullptr && visBuf->valid()) {
                    static_cast<void>(self->m_device.buffers().destroy(*visBuf));
                }
                if (mapBuf != nullptr && mapBuf->valid()) {
                    static_cast<void>(self->m_device.buffers().destroy(*mapBuf));
                }
                if (insertedEntry) {
                    self->retireViewResources(viewIt->second);
                    self->m_views.erase(viewIt);
                }
            }
        }
    } cleanupGuard{this, it, inserted, &cleanupArmed, &newlyAllocatedMap, &newlyAllocatedVis};

    const PublishedState& pub = state.published;

    // Choose a write visibility buffer slot distinct from readIndex whose prior GPU work is
    // strictly complete (or an unallocated slot). Never overwrite an in-flight buffer; if all
    // slots are somehow still busy, conservatively fall back to transient history-free execution
    // for this frame while preserving prior PublishedState intact.
    std::uint32_t writeIdx = 0u;
    bool foundSafe = false;
    for (std::uint32_t offset = 1u; offset < kMaxVisibilitySlots; ++offset) {
        const std::uint32_t candIdx = (pub.readIndex + offset) % kMaxVisibilitySlots;
        const auto& s = state.visBuffers[candIdx];
        if (!s.buffer.valid() || !s.lastUseSync.valid() ||
            m_device.queues().isComplete(s.lastUseSync).value_or(false)) {
            writeIdx = candIdx;
            foundSafe = true;
            break;
        }
    }
    if (!foundSafe) {
        return OcclusionHistoryLease{};
    }

    const std::uint32_t slotIdx = request.frameSlot % kMaxFrameSlots;
    auto& mapSlot = state.slotMapBuffers[slotIdx];
    const bool mapSlotInFlight = mapSlot.buffer.valid() && mapSlot.lastUseSync.valid() &&
                                 !m_device.queues().isComplete(mapSlot.lastUseSync).value_or(false);
    if (mapSlotInFlight) {
        return OcclusionHistoryLease{};
    }
    rhi::BufferHandle activeMapBuffer = mapSlot.buffer;

    if (!activeMapBuffer.valid() || mapSlot.capacity < neededCap) {
        const std::uint32_t nextCap = (std::max)(neededCap, mapSlot.capacity * 2u);
        auto created = m_device.buffers().create(
            {static_cast<std::uint64_t>(nextCap) * sizeof(std::uint32_t),
             rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst,
             rhi::MemoryDomain::CpuToGpu});
        if (!created) {
            return std::unexpected(created.error());
        }
        retiredMap = activeMapBuffer;
        activeMapBuffer = *created;
        newlyAllocatedMap = *created;
        newlyAllocatedMapCap = nextCap;
    }

    const bool validExtent =
        (pub.extent == request.extent) && request.extent.width > 0u && request.extent.height > 0u;
    const bool validScene = (pub.sceneGeneration == request.sceneGeneration);
    const bool validProj = mat4NearlyEqual(pub.unjitteredProj, request.unjitteredProj);
    const auto& readVisSlot = state.visBuffers[pub.readIndex];
    const bool hasPublishedGpuVis =
        pub.hasValidHistory && readVisSlot.buffer.valid() && readVisSlot.initialized;
    const bool historyUsable = hasPublishedGpuVis && hasCpuMetadata && !request.cameraCut &&
                               validExtent && validScene && validProj;

    // Build stable objectId -> previous index map. Any new, moved, recreated, resized-bounds,
    // material/alpha-changed, or unmatched object maps to kTwoPassForceMainSlot so Stage 1
    // conservatively routes it to Main DepthPrepass.
    m_scratchSlotMap.assign(neededCap, gpu::kTwoPassForceMainSlot);
    if (historyUsable && instanceCount > 0u) {
        for (std::uint32_t i = 0u; i < instanceCount; ++i) {
            const std::uint64_t objId = request.currentObjectIds[i];
            const PrevInstanceRecord* prevPtr = pub.records.find(objId);
            if (prevPtr == nullptr) {
                continue;
            }
            const PrevInstanceRecord& prev = *prevPtr;
            const auto& cur = request.currentInstances[i];
            const glm::vec3 curMin(cur.boundsMin.x, cur.boundsMin.y, cur.boundsMin.z);
            const glm::vec3 curMax(cur.boundsMax.x, cur.boundsMax.y, cur.boundsMax.z);
            bool materialMatched = (prev.materialIndex == cur.materialIndex);
            if (materialMatched && !request.currentMaterials.empty()) {
                if (cur.materialIndex >= request.currentMaterials.size() ||
                    !prev.hasMaterialFingerprint) {
                    materialMatched = false;
                } else {
                    const std::uint64_t curFp = computeMaterialOcclusionFingerprint(
                        request.currentMaterials[cur.materialIndex]);
                    materialMatched = (curFp == prev.materialFingerprint);
                }
            }
            if (materialMatched && prev.firstIndex == cur.firstIndex &&
                prev.indexCount == cur.indexCount && prev.vertexOffset == cur.vertexOffset &&
                vec3NearlyEqual(prev.boundsMin, curMin) &&
                vec3NearlyEqual(prev.boundsMax, curMax) &&
                mat4NearlyEqual(prev.modelMatrix, cur.modelMatrix) &&
                prev.prevIndex < pub.prevInstanceCount) {
                m_scratchSlotMap[i] = prev.prevIndex;
            }
        }
    }

    if (auto written = m_device.buffers().write(
            activeMapBuffer, 0u, std::as_bytes(std::span{m_scratchSlotMap.data(), neededCap}));
        !written) {
        return std::unexpected(written.error());
    }

    auto& writeVisSlot = state.visBuffers[writeIdx];
    rhi::BufferHandle writeBuffer = writeVisSlot.buffer;

    if (!writeBuffer.valid() || writeVisSlot.capacity < neededCap) {
        const std::uint32_t nextCap = (std::max)(neededCap, writeVisSlot.capacity * 2u);
        auto created = m_device.buffers().create(
            {static_cast<std::uint64_t>(nextCap) * sizeof(std::uint32_t),
             rhi::BufferUsage::StorageBuffer | rhi::BufferUsage::TransferDst |
                 rhi::BufferUsage::TransferSrc,
             rhi::MemoryDomain::DeviceLocal});
        if (!created) {
            return std::unexpected(created.error());
        }
        retiredVis = writeBuffer;
        writeBuffer = *created;
        newlyAllocatedVis = *created;
        newlyAllocatedVisCap = nextCap;
    }

    // Stage candidate records into ViewState::stagingRecords (reused flat hash table; zero
    // per-frame heap allocation in steady state and O(1) swap at commitPendingFrame).
    PendingCandidate cand{};
    cand.active = true;
    cand.createdEntry = inserted;
    cand.frozen = request.freezeHistory && historyUsable;
    cand.hasStagingRecords = !cand.frozen;
    cand.readUsed = historyUsable;
    cand.readIndex = pub.readIndex;
    cand.writeIndex = writeIdx;
    cand.mapSlotIndex = slotIdx;
    cand.sceneGeneration = request.sceneGeneration;
    cand.extent = request.extent;
    cand.unjitteredProj = request.unjitteredProj;
    cand.instanceCount = instanceCount;
    cand.newlyAllocatedVisBuffer = newlyAllocatedVis;
    cand.newlyAllocatedVisCap = newlyAllocatedVisCap;
    cand.retiredVisBuffer = retiredVis;
    cand.newlyAllocatedMapBuffer = newlyAllocatedMap;
    cand.newlyAllocatedMapCap = newlyAllocatedMapCap;
    cand.retiredMapBuffer = retiredMap;
    if (cand.hasStagingRecords) {
        if (hasCpuMetadata && instanceCount > 0u) {
            if (state.stagingRecords.resetFor(instanceCount)) {
                ++m_recordTableReallocCount;
            }
            for (std::uint32_t i = 0u; i < instanceCount; ++i) {
                const auto& cur = request.currentInstances[i];
                const bool hasMat = cur.materialIndex < request.currentMaterials.size();
                const std::uint64_t matFp = hasMat
                                                ? computeMaterialOcclusionFingerprint(
                                                      request.currentMaterials[cur.materialIndex])
                                                : 0u;
                state.stagingRecords.insertOrMarkDuplicate(
                    request.currentObjectIds[i],
                    PrevInstanceRecord{
                        .prevIndex = i,
                        .modelMatrix = cur.modelMatrix,
                        .boundsMin = glm::vec3(cur.boundsMin.x, cur.boundsMin.y, cur.boundsMin.z),
                        .boundsMax = glm::vec3(cur.boundsMax.x, cur.boundsMax.y, cur.boundsMax.z),
                        .firstIndex = cur.firstIndex,
                        .indexCount = cur.indexCount,
                        .vertexOffset = cur.vertexOffset,
                        .materialIndex = cur.materialIndex,
                        .materialFingerprint = matFp,
                        .hasMaterialFingerprint = hasMat,
                    });
            }
        } else {
            state.stagingRecords.clearKeepCapacity();
        }
    }

    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    state.pending = std::move(cand);
    m_pendingKeys.push_back(request.key);
    cleanupArmed = false;

    OcclusionHistoryLease lease{};
    lease.hasValidHistory = historyUsable;
    lease.frozen = state.pending.frozen;
    lease.prevVisibilityCount = historyUsable ? (std::max)(1u, pub.prevInstanceCount) : neededCap;
    lease.curVisibilityCount = neededCap;
    lease.prevSlotMapBuffer = activeMapBuffer;
    lease.prevVisibilityBuffer = historyUsable ? readVisSlot.buffer : rhi::BufferHandle{};
    lease.curVisibilityBuffer = writeBuffer;
    std::uint64_t vram = 0u;
    for (const auto& v : state.visBuffers) {
        vram += static_cast<std::uint64_t>(v.capacity) * sizeof(std::uint32_t);
    }
    if (newlyAllocatedVisCap > 0u) {
        vram += static_cast<std::uint64_t>(newlyAllocatedVisCap) * sizeof(std::uint32_t);
    }
    for (const auto& m : state.slotMapBuffers) {
        vram += static_cast<std::uint64_t>(m.capacity) * sizeof(std::uint32_t);
    }
    if (newlyAllocatedMapCap > 0u) {
        vram += static_cast<std::uint64_t>(newlyAllocatedMapCap) * sizeof(std::uint32_t);
    }
    lease.estimatedVramBytes = vram;
    return lease;
}

void OcclusionHistoryStore::commitPendingFrame(rhi::SyncPoint submitted) noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        const auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        PendingCandidate& cand = state.pending;
        if (!cand.active) {
            continue;
        }
        if (cand.disableOnly) {
            retireViewResources(state);
            state.published.hasValidHistory = false;
            state.published.sceneGeneration = 0u;
            state.published.extent = {};
            state.published.unjitteredProj = glm::mat4{1.0F};
            state.published.readIndex = 0u;
            state.published.prevInstanceCount = 0u;
            state.published.records.clearKeepCapacity();
            state.stagingRecords.clearKeepCapacity();
            cand = {};
            if (state.destroyDeferred) {
                m_views.erase(it);
            }
            continue;
        }

        if (cand.newlyAllocatedMapBuffer.valid()) {
            if (cand.retiredMapBuffer.valid()) {
                static_cast<void>(m_device.buffers().destroy(cand.retiredMapBuffer));
            }
            state.slotMapBuffers[cand.mapSlotIndex] = VisibilityBufferSlot{
                .buffer = cand.newlyAllocatedMapBuffer,
                .capacity = cand.newlyAllocatedMapCap,
                .initialized = true,
                .lastUseSync = submitted,
            };
        } else {
            state.slotMapBuffers[cand.mapSlotIndex].lastUseSync = submitted;
        }

        if (cand.readUsed) {
            state.visBuffers[cand.readIndex].lastUseSync = submitted;
        }

        if (cand.newlyAllocatedVisBuffer.valid()) {
            if (cand.retiredVisBuffer.valid()) {
                static_cast<void>(m_device.buffers().destroy(cand.retiredVisBuffer));
            }
            state.visBuffers[cand.writeIndex] = VisibilityBufferSlot{
                .buffer = cand.newlyAllocatedVisBuffer,
                .capacity = cand.newlyAllocatedVisCap,
                .initialized = true,
                .lastUseSync = submitted,
            };
        } else {
            state.visBuffers[cand.writeIndex].initialized = true;
            state.visBuffers[cand.writeIndex].lastUseSync = submitted;
        }

        if (!cand.frozen) {
            state.published.hasValidHistory = true;
            state.published.sceneGeneration = cand.sceneGeneration;
            state.published.extent = cand.extent;
            state.published.unjitteredProj = cand.unjitteredProj;
            state.published.readIndex = cand.writeIndex;
            state.published.prevInstanceCount = cand.instanceCount;
            if (cand.hasStagingRecords) {
                state.published.records.swap(state.stagingRecords);
            }
        }
        cand = {};

        if (state.destroyDeferred) {
            finalizeDeferredDestroy(key);
        }
    }
    m_pendingKeys.clear();
}

void OcclusionHistoryStore::abortPendingFrame() noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        const auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        const bool created = state.pending.createdEntry;
        discardCandidate(state);
        if (created || state.destroyDeferred) {
            retireViewResources(state);
            m_views.erase(it);
        }
    }
    m_pendingKeys.clear();
}

void OcclusionHistoryStore::abortView(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    ViewState& state = it->second;
    if (!state.pending.active) {
        return;
    }
    const bool created = state.pending.createdEntry;
    discardCandidate(state);
    std::erase(m_pendingKeys, key);
    if (created || state.destroyDeferred) {
        retireViewResources(state);
        m_views.erase(it);
    }
}

void OcclusionHistoryStore::destroyView(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    if (it->second.pending.active) {
        it->second.destroyDeferred = true;
        return;
    }
    retireViewResources(it->second);
    m_views.erase(it);
}

void OcclusionHistoryStore::releaseAll() noexcept {
    abortPendingFrame();
    for (auto& [key, state] : m_views) {
        retireViewResources(state);
    }
    m_views.clear();
    m_pendingKeys.clear();
}

std::uint64_t OcclusionHistoryStore::totalEstimatedVramBytes() const noexcept {
    std::uint64_t total = 0u;
    for (const auto& [key, state] : m_views) {
        for (const auto& v : state.visBuffers) {
            total += static_cast<std::uint64_t>(v.capacity) * sizeof(std::uint32_t);
        }
        for (const auto& m : state.slotMapBuffers) {
            total += static_cast<std::uint64_t>(m.capacity) * sizeof(std::uint32_t);
        }
    }
    return total;
}

} // namespace ar::render
