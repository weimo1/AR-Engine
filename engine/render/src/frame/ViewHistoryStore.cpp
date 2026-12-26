#include "frame/ViewHistoryStore.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <limits>
#include <utility>

#include "RenderTestHooks.h"
#include "render/frame/TemporalCamera.h"
#include "rhi/Device.h"

namespace ar::render {
namespace {

#ifdef AR_ENABLE_TEST_HOOKS
std::atomic<std::uint32_t> gFailHistoryImageCreateCounter{0u};

[[nodiscard]] bool shouldFailHistoryImageCreateForTesting() noexcept {
    std::uint32_t current = gFailHistoryImageCreateCounter.load(std::memory_order_acquire);
    while (current > 0u) {
        if (gFailHistoryImageCreateCounter.compare_exchange_weak(
                current, current - 1u, std::memory_order_acq_rel)) {
            return current == 1u;
        }
    }
    return false;
}
#endif

[[nodiscard]] core::Error
makeHistoryError(core::ErrorCategory category, core::ErrorStage stage, std::string message) {
    return core::Error{category, stage, std::move(message), std::nullopt};
}

[[nodiscard]] bool isSyncComplete(
    rhi::SyncPoint sp,
    const std::array<std::uint64_t, rhi::kMaxPhysicalQueues>& completed) noexcept {
    if (!sp.valid()) {
        return true;
    }
    if (sp.queueId >= rhi::kMaxPhysicalQueues) {
        return true;
    }
    return completed[sp.queueId] >= sp.value;
}

[[nodiscard]] rhi::SyncPoint latestSync(rhi::SyncPoint a, rhi::SyncPoint b) noexcept {
    if (!a.valid()) {
        return b;
    }
    if (!b.valid()) {
        return a;
    }
    return (b.value >= a.value) ? b : a;
}

[[nodiscard]] std::uint64_t estimatePairVramBytes(rhi::Extent2D extent) noexcept {
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(extent.width) * static_cast<std::uint64_t>(extent.height);
    // RGBA16F (8 B/px) + R32F (4 B/px) = 12 B/px.
    return pixels * 12u;
}

[[nodiscard]] bool projectionDiscontinuous(const CameraData& prev, const CameraData& cur) noexcept {
    if (prev.reverseZ != cur.reverseZ) {
        return true;
    }
    const glm::mat4 prevP = prev.effectiveUnjitteredProj();
    const glm::mat4 curP = cur.effectiveUnjitteredProj();
    // Perspective vs orthographic switch (proj[3][3] == 0 for perspective, 1 for orthographic).
    if ((std::abs(prevP[3][3]) < 0.5F) != (std::abs(curP[3][3]) < 0.5F)) {
        return true;
    }
    // Extreme focal-length discontinuity (> 2x jump in a single frame implies lens cut).
    if (std::abs(prevP[1][1]) > 1e-5F && std::abs(curP[1][1]) > 1e-5F) {
        const float ratio = std::abs(curP[1][1]) / std::abs(prevP[1][1]);
        if (ratio > 2.0F || ratio < 0.5F) {
            return true;
        }
    }
    return false;
}

} // namespace

#ifdef AR_ENABLE_TEST_HOOKS
namespace detail {
void failNextHistoryImageCreateForTesting(std::uint32_t failOnCallIndex) noexcept {
    gFailHistoryImageCreateCounter.store(failOnCallIndex, std::memory_order_release);
}
} // namespace detail
#endif

ViewHistoryStore::ViewHistoryStore(rhi::Device& device) noexcept : m_device(device) {}

ViewHistoryStore::~ViewHistoryStore() {
    releaseAll();
}

void ViewHistoryStore::retireImagePair(HistoryImagePair& pair) noexcept {
    if (pair.hdrColor.valid()) {
        static_cast<void>(m_device.images().destroy(pair.hdrColor));
        pair.hdrColor = {};
    }
    if (pair.refDepth.valid()) {
        static_cast<void>(m_device.images().destroy(pair.refDepth));
        pair.refDepth = {};
    }
    pair.extent = {};
    pair.lastWriteSync = {};
    pair.lastReadSync = {};
    pair.inUseByPendingFrame = false;
}

void ViewHistoryStore::retireMismatchedImages(ViewState& state, rhi::Extent2D extent) noexcept {
    for (std::size_t i = 0u; i < state.imagePool.size(); ++i) {
        auto& pair = state.imagePool[i];
        if (!pair.valid() || pair.extent == extent) {
            continue;
        }
        retireImagePair(pair);
        if (state.published.imageSlot == i) {
            state.published.imageSlot.reset();
        }
    }
}

void ViewHistoryStore::retireAllImages(ViewState& state) noexcept {
    for (auto& pair : state.imagePool) {
        retireImagePair(pair);
    }
    state.imagePool.clear();
    state.published.imageSlot.reset();
}

void ViewHistoryStore::discardCandidate(ViewState& state) noexcept {
    PendingCandidate& cand = state.pending;
    if (cand.reusedWriteSlot.has_value() && *cand.reusedWriteSlot < state.imagePool.size()) {
        state.imagePool[*cand.reusedWriteSlot].inUseByPendingFrame = false;
    }
    if (cand.stagedNewPair.has_value()) {
        // Staged candidate was never submitted to the GPU; destroy immediately.
        retireImagePair(*cand.stagedNewPair);
        cand.stagedNewPair.reset();
    }
    cand = {};
}

void ViewHistoryStore::finalizeDeferredDestroy(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    retireAllImages(it->second);
    m_views.erase(it);
}

std::expected<ViewHistoryStore::HistoryImagePair, core::Error>
ViewHistoryStore::createImagePair(rhi::Extent2D extent) {
#ifdef AR_ENABLE_TEST_HOOKS
    if (shouldFailHistoryImageCreateForTesting()) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "Injected ViewHistoryStore HDR image allocation failure"));
    }
#endif
    const auto& caps = m_device.caps();
    const auto hasStorage = [&](rhi::Format fmt) noexcept {
        const auto idx = static_cast<std::size_t>(fmt);
        return idx < caps.formatFeatures.size() &&
               (caps.formatFeatures[idx] & rhi::FormatFeatures::StorageImage) !=
                   rhi::FormatFeatures::None;
    };

    rhi::ImageDesc hdrDesc{};
    hdrDesc.type = rhi::ImageType::Image2D;
    hdrDesc.format = rhi::Format::Rgba16Float;
    hdrDesc.width = extent.width;
    hdrDesc.height = extent.height;
    hdrDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment |
                    rhi::ImageUsage::TransferSrc | rhi::ImageUsage::TransferDst;
    if (hasStorage(rhi::Format::Rgba16Float)) {
        hdrDesc.usage = hdrDesc.usage | rhi::ImageUsage::Storage;
    }
    hdrDesc.debugName = "ViewHistory.HdrColor";
    auto hdrImg = m_device.images().create(hdrDesc);
    if (!hdrImg) {
        return std::unexpected(std::move(hdrImg.error()));
    }

#ifdef AR_ENABLE_TEST_HOOKS
    if (shouldFailHistoryImageCreateForTesting()) {
        static_cast<void>(m_device.images().destroy(*hdrImg));
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::OutputFailed,
            core::ErrorStage::Output,
            "Injected ViewHistoryStore RefDepth image allocation failure"));
    }
#endif
    rhi::ImageDesc depthDesc{};
    depthDesc.type = rhi::ImageType::Image2D;
    depthDesc.format = rhi::Format::R32Float;
    depthDesc.width = extent.width;
    depthDesc.height = extent.height;
    depthDesc.usage = rhi::ImageUsage::Sampled | rhi::ImageUsage::ColorAttachment |
                      rhi::ImageUsage::TransferSrc | rhi::ImageUsage::TransferDst;
    if (hasStorage(rhi::Format::R32Float)) {
        depthDesc.usage = depthDesc.usage | rhi::ImageUsage::Storage;
    }
    depthDesc.debugName = "ViewHistory.RefDepth";
    auto depthImg = m_device.images().create(depthDesc);
    if (!depthImg) {
        static_cast<void>(m_device.images().destroy(*hdrImg));
        return std::unexpected(std::move(depthImg.error()));
    }

    HistoryImagePair pair{};
    pair.hdrColor = *hdrImg;
    pair.refDepth = *depthImg;
    pair.extent = extent;
    return pair;
}

std::expected<ViewHistoryStore::AcquiredWriteTarget, core::Error>
ViewHistoryStore::prepareWriteImageTarget(const ViewState& state, rhi::Extent2D extent) {
    auto completed = m_device.queues().refreshCompletedValues();
    if (!completed) {
        return std::unexpected(std::move(completed.error()));
    }

    bool hasMismatchedImages = false;
    std::size_t liveSameExtentCount = 0u;
    for (std::size_t i = 0u; i < state.imagePool.size(); ++i) {
        const auto& pair = state.imagePool[i];
        if (!pair.valid()) {
            continue;
        }
        if (pair.extent != extent) {
            hasMismatchedImages = true;
            continue;
        }
        ++liveSameExtentCount;
    }

    // 1. Prefer an already-allocated same-extent image pair whose last read & write have completed
    //    on the GPU and which is neither the currently published read source nor pending.
    for (std::size_t i = 0u; i < state.imagePool.size(); ++i) {
        if (state.published.imageSlot == i) {
            continue;
        }
        const auto& pair = state.imagePool[i];
        if (!pair.valid() || pair.inUseByPendingFrame || pair.extent != extent) {
            continue;
        }
        if (isSyncComplete(pair.lastWriteSync, *completed) &&
            isSyncComplete(pair.lastReadSync, *completed)) {
            AcquiredWriteTarget out{};
            out.reusedPoolSlot = i;
            out.retireMismatchedOnCommit = hasMismatchedImages;
            out.hdrColor = pair.hdrColor;
            out.refDepth = pair.refDepth;
            return out;
        }
    }

    // 2. Stage a fresh candidate pair if within per-view same-extent budget (maxFramesInFlight +
    // 1).
    //    On resize, liveSameExtentCount == 0 so at most one candidate pair is staged without
    //    retiring prior published images until commitPendingFrame() succeeds.
    const std::size_t maxPoolPairs =
        static_cast<std::size_t>((std::max)(2u, m_device.frameClock().maxFramesInFlight())) + 1u;
    if (liveSameExtentCount < maxPoolPairs) {
        auto pair = createImagePair(extent);
        if (!pair) {
            return std::unexpected(std::move(pair.error()));
        }
        AcquiredWriteTarget out{};
        out.hdrColor = pair->hdrColor;
        out.refDepth = pair->refDepth;
        out.stagedNewPair = *pair;
        out.retireMismatchedOnCommit = hasMismatchedImages;
        return out;
    }

    // 3. Same-extent pool is at budget and all non-published slots are still in flight: wait
    //    strictly on the earliest-completing candidate SyncPoint (NEVER Device::waitIdle()).
    std::optional<std::size_t> earliestIdx;
    rhi::SyncPoint earliestSync{};
    for (std::size_t i = 0u; i < state.imagePool.size(); ++i) {
        if (state.published.imageSlot == i) {
            continue;
        }
        const auto& pair = state.imagePool[i];
        if (!pair.valid() || pair.inUseByPendingFrame || pair.extent != extent) {
            continue;
        }
        const rhi::SyncPoint busyUntil = latestSync(pair.lastWriteSync, pair.lastReadSync);
        if (!earliestIdx.has_value() || busyUntil.value < earliestSync.value) {
            earliestIdx = i;
            earliestSync = busyUntil;
        }
    }
    if (!earliestIdx.has_value()) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Output,
            "ViewHistoryStore has no available image slot for pending write"));
    }
    if (earliestSync.valid()) {
        if (auto waited = m_device.queues().wait(earliestSync); !waited) {
            return std::unexpected(std::move(waited.error()));
        }
    }
    const auto& reused = state.imagePool[*earliestIdx];
    AcquiredWriteTarget out{};
    out.reusedPoolSlot = *earliestIdx;
    out.retireMismatchedOnCommit = hasMismatchedImages;
    out.hdrColor = reused.hdrColor;
    out.refDepth = reused.refDepth;
    return out;
}

std::expected<bool, core::Error> ViewHistoryStore::stageViewDisabled(ViewHistoryKey key) {
    if (!key.valid()) {
        return false;
    }
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return false;
    }
    ViewState& state = it->second;
    if (state.pending.active) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "ViewHistoryStore rejects duplicate registration for the same ViewHistoryKey within "
            "one frame"));
    }
    const bool hasAnythingToClear = state.published.hasCamera ||
                                    state.published.hasObjectTransforms || !state.imagePool.empty();
    if (!hasAnythingToClear) {
        return false;
    }

    // Pre-reserve m_pendingKeys before arming candidate so commit/abort remain noexcept.
    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    PendingCandidate cand{};
    cand.active = true;
    cand.disableOnly = true;
    cand.resetOccurred = true;
    cand.resetReason = HistoryResetReason::Disabled;
    cand.retireAllImagesOnCommit = !state.imagePool.empty();
    state.pending = std::move(cand);
    m_pendingKeys.push_back(key);
    return true;
}

std::expected<ViewHistoryLease, core::Error> ViewHistoryStore::beginView(
    const ViewHistoryBeginRequest& request,
    std::vector<gpu::InstancePrevTransformGpu>& outPrevTransforms) {
    outPrevTransforms.clear();

    // Temporary views (invalid key) never allocate or mutate cross-frame history.
    if (!request.key.valid()) {
        ViewHistoryLease lease{};
        lease.resetReason = HistoryResetReason::FirstFrame;
        if (request.needsJitter) {
            const std::uint32_t phase = request.settings.fixedJitterPhase.value_or(0u);
            lease.activeJitterPhase = phase;
            lease.activeJitterPixels = halton23JitterPixels(phase, request.settings.jitterPeriod);
        }
        if (request.needsObjectHistory) {
            const std::size_t count = request.currentInstances.size();
            outPrevTransforms.resize(count);
            for (std::size_t i = 0u; i < count; ++i) {
                outPrevTransforms[i].prevModelMatrix = request.currentInstances[i].modelMatrix;
                outPrevTransforms[i].meta = {0u, 0u, 0u, 0u};
            }
            m_totalObjectHistoryCopies += static_cast<std::uint64_t>(count);
        }
        return lease;
    }

    const auto existingIt = m_views.find(request.key);
    const ViewState* existingState = (existingIt != m_views.end()) ? &existingIt->second : nullptr;
    if (existingState != nullptr && existingState->pending.active) {
        return std::unexpected(makeHistoryError(
            core::ErrorCategory::InvalidState,
            core::ErrorStage::Validation,
            "ViewHistoryStore rejects duplicate history registration for the same ViewHistoryKey "
            "within one frame"));
    }

    const PublishedState emptyPublished{};
    const PublishedState& pub =
        (existingState != nullptr) ? existingState->published : emptyPublished;

    // Read-only incarnation check (never mutates committed incarnation until commit!).
    const auto prevIncIt = m_latestIncarnationByViewId.find(request.key.viewId);
    const bool recreatedView =
        !pub.hasCamera && !pub.wasDisabled && prevIncIt != m_latestIncarnationByViewId.end() &&
        prevIncIt->second.hasCommitted && prevIncIt->second.committed != request.key.incarnation;

    // Determine continuity vs explicit reset reason.
    HistoryResetReason resetReason = HistoryResetReason::None;
    if (!pub.hasCamera) {
        if (pub.wasDisabled) {
            resetReason = HistoryResetReason::Disabled;
        } else {
            resetReason =
                recreatedView ? HistoryResetReason::ViewRecreated : HistoryResetReason::FirstFrame;
        }
    } else if (request.cameraCut) {
        resetReason = HistoryResetReason::CameraCut;
    } else if (pub.sceneGeneration != request.sceneGeneration) {
        resetReason = HistoryResetReason::SceneChanged;
    } else if (pub.extent != request.extent) {
        resetReason = HistoryResetReason::Resize;
    } else if (projectionDiscontinuous(pub.unjitteredCamera, request.unjitteredCamera)) {
        resetReason = HistoryResetReason::ProjectionDiscontinuity;
    } else if (pub.aaModeTag != request.aaModeTag) {
        resetReason = HistoryResetReason::AaModeChanged;
    }

    const bool canReadPreviousCamera = pub.hasCamera && (resetReason == HistoryResetReason::None);
    const bool canReadPreviousTransforms = canReadPreviousCamera && pub.hasObjectTransforms;

    ViewHistoryLease lease{};
    lease.hasPreviousCamera = canReadPreviousCamera;
    lease.hasPreviousObjectTransforms = canReadPreviousTransforms;
    lease.resetReason = resetReason;
    if (canReadPreviousCamera) {
        lease.previousCamera = pub.unjitteredCamera;
        lease.previousJitterPixels = pub.jitterPixels;
        lease.historyAge =
            static_cast<std::uint32_t>((std::min)(pub.historyAge, std::uint64_t{0xFFFFFFFFu}));
    } else {
        lease.previousCamera = request.unjitteredCamera;
        lease.previousJitterPixels = {0.0F, 0.0F};
        lease.historyAge = 0u;
    }

    // Resolve jitter phase & pixel offset (only active when explicitly requested).
    const std::uint32_t period = std::clamp(request.settings.jitterPeriod, 1u, kMaxJitterPeriod);
    std::uint32_t activePhase = 0u;
    if (request.needsJitter) {
        if (request.settings.fixedJitterPhase.has_value()) {
            activePhase = *request.settings.fixedJitterPhase % period;
        } else if (resetReason != HistoryResetReason::None) {
            activePhase = 0u;
        } else {
            activePhase = pub.nextJitterPhase % period;
        }
        lease.activeJitterPhase = activePhase;
        lease.activeJitterPixels = halton23JitterPixels(activePhase, period);
    }

    // Stage candidate completely BEFORE touching m_views or any published state.
    PendingCandidate cand{};
    cand.active = true;
    cand.willPublishCamera =
        request.isFinalView || request.settings.debugView != TemporalDebugView::None;
    cand.willPublishTransforms = cand.willPublishCamera && request.needsObjectHistory;
    cand.advanceJitter = request.needsJitter && !request.settings.jitterPaused &&
                         !request.settings.fixedJitterPhase.has_value();
    cand.resetOccurred = (resetReason != HistoryResetReason::None);
    cand.resetReason = resetReason;
    cand.sceneGeneration = request.sceneGeneration;
    cand.extent = request.extent;
    cand.aaModeTag = request.aaModeTag;
    cand.nextJitterPhase = cand.advanceJitter ? ((activePhase + 1u) % period) : pub.nextJitterPhase;
    cand.unjitteredCamera = request.unjitteredCamera;
    cand.jitterPixels = lease.activeJitterPixels;

    // RAII guard ensures any staged GPU image pair is destroyed if a subsequent allocation throws
    // or returns an error before insertion completes.
    struct StagedPairGuard {
        ViewHistoryStore& store;
        std::optional<HistoryImagePair>& pair;
        bool armed = true;
        ~StagedPairGuard() {
            if (armed && pair.has_value()) {
                store.retireImagePair(*pair);
                pair.reset();
            }
        }
    } stagedPairGuard{*this, cand.stagedNewPair, true};

    // Prepare physical HDR/Depth history targets without mutating existing published images.
    if (request.needsHistoryImages() && request.extent.width > 0u && request.extent.height > 0u) {
        if (canReadPreviousCamera && existingState != nullptr && pub.imageSlot.has_value() &&
            *pub.imageSlot < existingState->imagePool.size()) {
            const auto& pubPair = existingState->imagePool[*pub.imageSlot];
            if (pubPair.valid() && pubPair.extent == request.extent) {
                cand.readImageSlot = pub.imageSlot;
                if (request.needsColorHistory) {
                    lease.readHdrHistory = pubPair.hdrColor;
                    lease.hasReadableColorHistory = true;
                }
                if (request.needsDepthHistory) {
                    lease.readDepthHistory = pubPair.refDepth;
                    lease.hasReadableDepthHistory = true;
                }
            }
        }

        const ViewState emptyViewState{};
        auto target = prepareWriteImageTarget(
            existingState != nullptr ? *existingState : emptyViewState, request.extent);
        if (!target) {
            return std::unexpected(std::move(target.error()));
        }
        cand.reusedWriteSlot = target->reusedPoolSlot;
        cand.stagedNewPair = target->stagedNewPair;
        cand.retireMismatchedImagesOnCommit = target->retireMismatchedOnCommit;
        lease.writeHdrHistory = target->hdrColor;
        lease.writeDepthHistory = target->refDepth;
    } else if (
        !request.needsHistoryImages() && existingState != nullptr &&
        !existingState->imagePool.empty()) {
        // Defer image retirement strictly to commitPendingFrame() so abort preserves prior images.
        cand.retireAllImagesOnCommit = true;
    }

    // Only traverse instances & build object transform history when a consumer actually needs it.
    const std::size_t count = request.currentInstances.size();
    const bool hasIds = request.currentObjectIds.size() == count;
    if (request.needsObjectHistory) {
        outPrevTransforms.resize(count);
        for (std::size_t i = 0u; i < count; ++i) {
            const auto& cur = request.currentInstances[i];
            auto& dst = outPrevTransforms[i];
            dst.prevModelMatrix = cur.modelMatrix;
            dst.meta = {0u, 0u, 0u, 0u};
            if (canReadPreviousTransforms && hasIds) {
                const std::uint64_t objId = request.currentObjectIds[i];
                if (const auto it = pub.objectTransforms.find(objId);
                    it != pub.objectTransforms.end()) {
                    const auto& prev = it->second;
                    if (prev.firstIndex == cur.firstIndex && prev.indexCount == cur.indexCount &&
                        prev.vertexOffset == cur.vertexOffset) {
                        dst.prevModelMatrix = prev.modelMatrix;
                        dst.meta = {1u, 0u, 0u, 0u};
                    }
                }
            }
        }
        cand.preparedObjectCount = static_cast<std::uint64_t>(count);

        if (cand.willPublishTransforms && hasIds) {
            cand.objectTransforms.reserve(count);
            for (std::size_t i = 0u; i < count; ++i) {
                const auto& cur = request.currentInstances[i];
                cand.objectTransforms[request.currentObjectIds[i]] = PrevObjectTransform{
                    cur.modelMatrix, cur.firstIndex, cur.indexCount, cur.vertexOffset};
            }
        }
    }

    // Pre-allocate all nodes needed by noexcept commitPendingFrame() BEFORE arming state.
    m_pendingKeys.reserve(m_pendingKeys.size() + 1u);
    auto [incIt, insertedIncEntry] =
        m_latestIncarnationByViewId.emplace(request.key.viewId, IncarnationRecord{});

    struct IncarnationEntryGuard {
        std::unordered_map<std::uint32_t, IncarnationRecord>& map;
        std::uint32_t viewId;
        bool removeOnExit = false;
        ~IncarnationEntryGuard() {
            if (removeOnExit) {
                if (const auto it = map.find(viewId); it != map.end() && !it->second.hasCommitted) {
                    map.erase(it);
                }
            }
        }
    } incGuard{m_latestIncarnationByViewId, request.key.viewId, insertedIncEntry};

    ViewState* statePtr = nullptr;
    bool insertedNewEntry = false;
    if (existingIt != m_views.end()) {
        statePtr = &existingIt->second;
    } else {
        auto [insertedIt, inserted] = m_views.emplace(request.key, ViewState{});
        statePtr = &insertedIt->second;
        insertedNewEntry = inserted;
    }

    // Rollback newly created m_views entry if reserving imagePool throws.
    struct EntryGuard {
        std::unordered_map<ViewHistoryKey, ViewState, KeyHash>& views;
        ViewHistoryKey key;
        bool removeOnExit = false;
        ~EntryGuard() {
            if (removeOnExit) {
                views.erase(key);
            }
        }
    } entryGuard{m_views, request.key, insertedNewEntry};

    if (cand.stagedNewPair.has_value()) {
        statePtr->imagePool.reserve(statePtr->imagePool.size() + 1u);
    }

    // Commit point of preparation (no more throwing operations below this line).
    cand.createdEntry = insertedNewEntry;
    cand.createdIncarnationEntry = insertedIncEntry;
    if (cand.reusedWriteSlot.has_value()) {
        statePtr->imagePool[*cand.reusedWriteSlot].inUseByPendingFrame = true;
    }
    m_totalObjectHistoryCopies += cand.preparedObjectCount;
    stagedPairGuard.armed = false;
    entryGuard.removeOnExit = false;
    incGuard.removeOnExit = false;
    statePtr->pending = std::move(cand);
    m_pendingKeys.push_back(request.key);
    return lease;
}

void ViewHistoryStore::commitPendingFrame(rhi::SyncPoint submitted) noexcept {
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
            if (cand.retireAllImagesOnCommit) {
                retireAllImages(state);
            }
            state.published.hasCamera = false;
            state.published.hasObjectTransforms = false;
            state.published.wasDisabled = true;
            state.published.objectTransforms.clear();
            state.published.historyAge = 0u;
            state.published.nextJitterPhase = 0u;
            state.published.lastResetReason = HistoryResetReason::Disabled;
            state.published.lastPreparedObjectCount = 0u;
            cand = {};
            if (state.destroyDeferred) {
                finalizeDeferredDestroy(key);
            }
            continue;
        }

        // Record committed incarnation strictly in pre-allocated node (zero allocation, noexcept).
        if (auto incIt = m_latestIncarnationByViewId.find(key.viewId);
            incIt != m_latestIncarnationByViewId.end()) {
            incIt->second.committed = key.incarnation;
            incIt->second.hasCommitted = true;
        }

        if (cand.readImageSlot.has_value() && *cand.readImageSlot < state.imagePool.size()) {
            auto& rPair = state.imagePool[*cand.readImageSlot];
            rPair.lastReadSync = latestSync(rPair.lastReadSync, submitted);
        }

        if (cand.retireAllImagesOnCommit) {
            retireAllImages(state);
        } else if (cand.retireMismatchedImagesOnCommit) {
            retireMismatchedImages(state, cand.extent);
        }

        if (cand.reusedWriteSlot.has_value() && *cand.reusedWriteSlot < state.imagePool.size()) {
            auto& wPair = state.imagePool[*cand.reusedWriteSlot];
            wPair.lastWriteSync = latestSync(wPair.lastWriteSync, submitted);
            wPair.inUseByPendingFrame = false;
            state.published.imageSlot = cand.reusedWriteSlot;
        } else if (cand.stagedNewPair.has_value()) {
            HistoryImagePair committedPair = *cand.stagedNewPair;
            committedPair.lastWriteSync = latestSync(committedPair.lastWriteSync, submitted);
            committedPair.inUseByPendingFrame = false;
            cand.stagedNewPair.reset();

            std::optional<std::size_t> emptyIdx;
            for (std::size_t i = 0u; i < state.imagePool.size(); ++i) {
                if (!state.imagePool[i].valid()) {
                    emptyIdx = i;
                    break;
                }
            }
            if (emptyIdx.has_value()) {
                state.imagePool[*emptyIdx] = committedPair;
                state.published.imageSlot = *emptyIdx;
            } else {
                // Capacity was pre-reserved in beginView() so push_back is non-allocating.
                state.imagePool.push_back(committedPair);
                state.published.imageSlot = state.imagePool.size() - 1u;
            }
        }

        if (cand.willPublishCamera) {
            state.published.hasCamera = true;
            state.published.wasDisabled = false;
            state.published.sceneGeneration = cand.sceneGeneration;
            state.published.extent = cand.extent;
            state.published.aaModeTag = cand.aaModeTag;
            state.published.unjitteredCamera = cand.unjitteredCamera;
            state.published.jitterPixels = cand.jitterPixels;
            state.published.nextJitterPhase = cand.nextJitterPhase;
            state.published.lastResetReason = cand.resetReason;
            state.published.historyAge =
                cand.resetOccurred ? 1u : (state.published.historyAge + 1u);
            state.published.lastPreparedObjectCount = cand.preparedObjectCount;
            state.published.totalObjectHistoryCopies += cand.preparedObjectCount;
            if (cand.willPublishTransforms) {
                state.published.objectTransforms.swap(cand.objectTransforms);
                state.published.hasObjectTransforms = true;
            } else {
                state.published.objectTransforms.clear();
                state.published.hasObjectTransforms = false;
            }
        }

        const bool removeEmptyEntry =
            cand.createdEntry && !state.published.hasCamera && state.imagePool.empty();
        cand = {};
        if (state.destroyDeferred) {
            finalizeDeferredDestroy(key);
        } else if (removeEmptyEntry) {
            m_views.erase(it);
        }
    }
    m_pendingKeys.clear();
}

void ViewHistoryStore::abortPendingFrame() noexcept {
    for (const ViewHistoryKey key : m_pendingKeys) {
        const auto it = m_views.find(key);
        if (it == m_views.end()) {
            continue;
        }
        ViewState& state = it->second;
        const bool removeOrphan = state.pending.createdEntry && !state.published.hasCamera;
        const bool cleanupIncarnation = state.pending.createdIncarnationEntry;
        const bool deferredDestroy = state.destroyDeferred;
        discardCandidate(state);
        if (cleanupIncarnation) {
            if (const auto incIt = m_latestIncarnationByViewId.find(key.viewId);
                incIt != m_latestIncarnationByViewId.end() && !incIt->second.hasCommitted) {
                m_latestIncarnationByViewId.erase(incIt);
            }
        }
        if (deferredDestroy) {
            finalizeDeferredDestroy(key);
        } else if (removeOrphan) {
            m_views.erase(it);
        }
    }
    m_pendingKeys.clear();
}

void ViewHistoryStore::abortView(ViewHistoryKey key) noexcept {
    if (!key.valid()) {
        return;
    }
    if (const auto it = m_views.find(key); it != m_views.end()) {
        ViewState& state = it->second;
        const bool removeOrphan = state.pending.createdEntry && !state.published.hasCamera;
        const bool cleanupIncarnation = state.pending.createdIncarnationEntry;
        const bool deferredDestroy = state.destroyDeferred;
        discardCandidate(state);
        if (cleanupIncarnation) {
            if (const auto incIt = m_latestIncarnationByViewId.find(key.viewId);
                incIt != m_latestIncarnationByViewId.end() && !incIt->second.hasCommitted) {
                m_latestIncarnationByViewId.erase(incIt);
            }
        }
        if (deferredDestroy) {
            finalizeDeferredDestroy(key);
        } else if (removeOrphan) {
            m_views.erase(it);
        }
    }
    std::erase(m_pendingKeys, key);
}

void ViewHistoryStore::destroyView(ViewHistoryKey key) noexcept {
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return;
    }
    if (it->second.pending.active) {
        // View images are currently imported into the active RenderGraph. Defer retirement and
        // entry erasure until the active frame commits or aborts.
        it->second.destroyDeferred = true;
        return;
    }
    retireAllImages(it->second);
    m_views.erase(it);
}

void ViewHistoryStore::releaseAll() noexcept {
    abortPendingFrame();
    for (auto& [key, state] : m_views) {
        retireAllImages(state);
    }
    m_views.clear();
    m_latestIncarnationByViewId.clear();
}

ViewHistoryStats ViewHistoryStore::stats(ViewHistoryKey key) const noexcept {
    ViewHistoryStats out{};
    const auto it = m_views.find(key);
    if (it == m_views.end()) {
        return out;
    }
    const ViewState& state = it->second;
    const PublishedState& pub = state.published;
    out.exists = true;
    out.hasPreviousCamera = pub.hasCamera;
    out.hasPreviousObjectTransforms = pub.hasObjectTransforms;
    out.hasValidHistory = pub.hasCamera;
    out.destroyDeferred = state.destroyDeferred;
    if (pub.imageSlot.has_value() && *pub.imageSlot < state.imagePool.size()) {
        const auto& pair = state.imagePool[*pub.imageSlot];
        if (pair.valid() && pair.extent == pub.extent) {
            out.hasReadableColorHistory = pair.hdrColor.valid();
            out.hasReadableDepthHistory = pair.refDepth.valid();
        }
    }
    out.historyAge = pub.historyAge;
    out.nextJitterPhase = pub.nextJitterPhase;
    out.lastResetReason = pub.lastResetReason;
    out.lastPreparedObjectCount = pub.lastPreparedObjectCount;
    out.totalObjectHistoryCopies = pub.totalObjectHistoryCopies;
    for (const auto& pair : state.imagePool) {
        if (pair.valid()) {
            ++out.liveImagePairCount;
            out.estimatedVramBytes += estimatePairVramBytes(pair.extent);
        }
    }
    return out;
}

std::size_t ViewHistoryStore::totalLiveImagePairs() const noexcept {
    std::size_t total = 0u;
    for (const auto& [key, state] : m_views) {
        for (const auto& pair : state.imagePool) {
            if (pair.valid()) {
                ++total;
            }
        }
    }
    return total;
}

std::uint64_t ViewHistoryStore::totalEstimatedVramBytes() const noexcept {
    std::uint64_t bytes = 0u;
    for (const auto& [key, state] : m_views) {
        for (const auto& pair : state.imagePool) {
            if (pair.valid()) {
                bytes += estimatePairVramBytes(pair.extent);
            }
        }
    }
    return bytes;
}

} // namespace ar::render
